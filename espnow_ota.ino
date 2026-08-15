#include <WiFi.h>
#include <esp_now.h>
#include <SPI.h>
#include <SD.h>
#include <FS.h>
#include <Update.h>
#include <ArduinoJson.h>
#include <nvs_flash.h>
#include <nvs.h>
#include "mbedtls/sha256.h"
#include "esp32/rom/crc.h"
#include "esp_ota_ops.h"

// --- Configuration ---
// IMPORTANT: Replace this with the MAC address of your Gateway ESP32!
const String GATEWAY_MAC_STR = "F0:24:F9:5A:4A:C4"; 
uint8_t broadcast_mac[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

const char* softAP_ssid = "ESP32_Firmware_AP";
const char* softAP_password = "password123";
const int TCP_PORT = 5000;
const int SD_CS_PIN = 5;

// --- Globals ---
bool isGateway = false;
nvs_handle_t my_nvs_handle;

// --- Data Structures ---
struct __attribute__((packed)) FirmwareHeader {
  uint32_t fw_id;
  uint32_t seq;
  uint32_t total_chunks;
  uint16_t len;
  uint32_t crc32;
};

#define MSG_TYPE_META 1
#define MSG_TYPE_CHUNK 2
#define MSG_TYPE_ACK 3

typedef struct __attribute__((packed)) {
    uint8_t type; 
    uint16_t data_len;
    uint8_t data[240]; 
} EspNowPacket;

typedef struct __attribute__((packed)) {
    uint8_t type; 
    uint32_t seq; 
} EspNowAck;

// --- Gateway Variables ---
WiFiServer server(TCP_PORT);
volatile bool target_ack_received = false;
volatile uint32_t target_ack_seq = 0;

// --- Target Variables ---
volatile bool target_has_data = false;
EspNowPacket target_rx_packet;
uint8_t gateway_mac_addr[6];

// --- State Tracking ---
uint32_t current_fw_id = 0;
uint32_t expected_total_chunks = 0;
uint32_t target_chunks_received = 0;
uint32_t target_expected_seq = 0;
File target_file;
String current_expected_sha = "";
uint32_t incoming_version = 0;

void handleClientTCP(WiFiClient client);
void handleTargetData();
bool verifySHA256(fs::FS &fs, const String& rebuilt_path, const String& expected_sha);
String calculateFileSHA256(fs::FS &fs, const String& path);
void deleteDirectory(fs::FS &fs, const String &path);
bool performOTAUpdate(fs::FS &fs, const String& path);
bool send_to_target_with_retry(uint8_t* data, size_t len, uint32_t expected_seq);
void finalizeUpdate(String rebuilt_path, uint32_t version);

// --- ESP-NOW Callbacks ---
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void OnDataRecv(const esp_now_recv_info_t *esp_now_info, const uint8_t *incomingData, int len) {
    const uint8_t* mac_addr = esp_now_info->src_addr;
#else
void OnDataRecv(const uint8_t * mac_addr, const uint8_t *incomingData, int len) {
#endif
    if (len == sizeof(EspNowAck)) {
        EspNowAck* ack = (EspNowAck*)incomingData;
        if (ack->type == MSG_TYPE_ACK) {
            target_ack_seq = ack->seq;
            target_ack_received = true;
        }
    } else {
        if (!isGateway && len <= sizeof(EspNowPacket)) {
            memcpy(&target_rx_packet, incomingData, len);
            memcpy(gateway_mac_addr, mac_addr, 6);
            
            if (!esp_now_is_peer_exist(gateway_mac_addr)) {
                esp_now_peer_info_t peerInfo = {};
                memcpy(peerInfo.peer_addr, gateway_mac_addr, 6);
                peerInfo.channel = 0;  
                peerInfo.encrypt = false;
                esp_now_add_peer(&peerInfo);
            }
            
            target_has_data = true;
        }
    }
}

void setup() {
    Serial.begin(115200);
    delay(1000);
    
    Serial.println("\n***********************************");
    Serial.println("  FACTORY OTA UPDATER STARTED      ");
    Serial.println("***********************************\n");
    
    // 1. Init NVS
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    nvs_open("storage", NVS_READWRITE, &my_nvs_handle);

    // 2. Init SD Card
    if (!SD.begin(SD_CS_PIN)) {
        Serial.println("❌ SD Card Mount Failed. Halting.");
        while (1);
    }
    
    // 3. Check for Automatic Rollback!
    uint8_t boot_fails = 0;
    nvs_get_u8(my_nvs_handle, "ota_boot_fails", &boot_fails);
    
    if (boot_fails > 3) {
        Serial.println("⚠️ OTA BOOT FAIL DETECTED! Normal App crashed repeatedly.");
        uint32_t rollback_version = 0;
        nvs_get_u32(my_nvs_handle, "rollback_version", &rollback_version);
        
        if (rollback_version > 0) {
            String rollback_file = "/fw/fw_v" + String(rollback_version) + ".bin";
            Serial.println("Restoring rollback firmware: " + rollback_file);
            
            if (SD.exists(rollback_file)) {
                if (performOTAUpdate(SD, rollback_file)) {
                    // Reset states for the rolled-back version
                    nvs_set_u32(my_nvs_handle, "current_version", rollback_version);
                    nvs_set_u8(my_nvs_handle, "ota_pending_verify", 1);
                    nvs_set_u8(my_nvs_handle, "ota_boot_fails", 0);
                    nvs_commit(my_nvs_handle);
                    
                    Serial.println("Rollback flashed! Rebooting to recovered Normal App.");
                    delay(2000);
                    ESP.restart();
                }
            } else {
                Serial.println("❌ Rollback file not found on SD card!");
            }
        }
        // Clear boot fails so we don't loop here forever; we wait for a new PC update
        nvs_set_u8(my_nvs_handle, "ota_boot_fails", 0);
        nvs_commit(my_nvs_handle);
    }

    // 4. Determine Role
    WiFi.mode(WIFI_AP_STA);
    String myMac = WiFi.macAddress();
    Serial.println("My MAC Address: " + myMac);
    
    if (myMac.equalsIgnoreCase(GATEWAY_MAC_STR)) {
        isGateway = true;
        Serial.println("ROLE: GATEWAY (TCP Server + ESP-NOW Sender)");
        WiFi.softAP(softAP_ssid, softAP_password);
        Serial.print("AP IP Address: ");
        Serial.println(WiFi.softAPIP());
        server.begin();
    } else {
        isGateway = false;
        Serial.println("ROLE: TARGET (ESP-NOW Receiver)");
        WiFi.disconnect();
    }

    if (esp_now_init() != ESP_OK) {
        Serial.println("❌ ESPNOW Init Failed");
        return;
    }
    esp_now_register_recv_cb(OnDataRecv);
    
    if (isGateway) {
        esp_now_peer_info_t peerInfo = {};
        memcpy(peerInfo.peer_addr, broadcast_mac, 6);
        peerInfo.channel = 0;  
        peerInfo.encrypt = false;
        esp_now_add_peer(&peerInfo);
    }
    
    Serial.println("\nWaiting for incoming OTA update...");
}

void loop() {
    if (isGateway) {
        WiFiClient client = server.available();
        if (client) {
            Serial.printf("\n▶️ Client connected from: %s\n", client.remoteIP().toString().c_str());
            handleClientTCP(client);
            client.stop();
            Serial.println("⏹️ Client disconnected.");
        }
    } else {
        if (target_has_data) {
            handleTargetData();
        }
    }
}

bool send_to_target_with_retry(uint8_t* data, size_t len, uint32_t expected_seq) {
    for (int i=0; i<5; i++) {
        target_ack_received = false;
        esp_now_send(broadcast_mac, data, len);
        unsigned long start_wait = millis();
        while (!target_ack_received && millis() - start_wait < 1000) { delay(1); }
        if (target_ack_received && target_ack_seq == expected_seq) {
            return true;
        }
        Serial.printf("\n⚠️ [Retry %d] Waiting for Target ACK %u...\n", i+1, expected_seq);
    }
    return false;
}

void handleClientTCP(WiFiClient client) {
    uint32_t meta_len;
    if (client.readBytes((char*)&meta_len, sizeof(meta_len)) != sizeof(meta_len)) { return; }
    if (meta_len == 0 || meta_len > 230) { return; }
    
    char meta_buffer[meta_len + 1];
    client.readBytes(meta_buffer, meta_len);
    meta_buffer[meta_len] = '\0';

    DynamicJsonDocument doc(1024);
    DeserializationError error = deserializeJson(doc, meta_buffer);
    if (error) { client.print("META_FAIL"); return; }

    uint32_t fw_id = doc["fw_id"];
    uint32_t total_chunks = doc["total_chunks"];
    String expected_sha = doc["sha256"];
    incoming_version = doc["version"] | 0;

    Serial.printf("Gateway: Received OTA Metadata. ID: %u, Chunks: %u, Version: %u\n", fw_id, total_chunks, incoming_version);
    
    // Forward Metadata to Target
    EspNowPacket pkt;
    pkt.type = MSG_TYPE_META;
    pkt.data_len = meta_len;
    memcpy(pkt.data, meta_buffer, meta_len);
    
    Serial.println("Gateway: Forwarding Metadata to Target...");
    if (!send_to_target_with_retry((uint8_t*)&pkt, sizeof(pkt.type) + sizeof(pkt.data_len) + meta_len, 0xFFFFFFFF)) {
        Serial.println("❌ Target did not ACK metadata. Aborting.");
        client.print("META_TARGET_FAIL");
        return;
    }

    String base_path = "/fw";
    if (!SD.exists(base_path)) SD.mkdir(base_path);
    String fw_path = base_path + "/" + String(fw_id, HEX);
    if (SD.exists(fw_path)) deleteDirectory(SD, fw_path);
    SD.mkdir(fw_path);

    File gateway_file = SD.open(fw_path + "/rebuilt.bin", FILE_WRITE);
    if (!gateway_file) {
        client.print("META_FAIL");
        return;
    }

    client.print("META_OK");
    
    uint32_t chunks_received = 0;
    unsigned long last_data_time = millis();
    const unsigned long timeout_ms = 10000;

    while (chunks_received < total_chunks) {
        if (!client.connected() || (millis() - last_data_time > timeout_ms)) {
            Serial.println("\n❌ Client timeout or disconnected.");
            return;
        }
        if (client.available() < sizeof(FirmwareHeader)) { delay(10); continue; }

        last_data_time = millis();
        FirmwareHeader header;
        client.readBytes((uint8_t*)&header, sizeof(FirmwareHeader));

        while (client.available() < header.len) {
            if (millis() - last_data_time > timeout_ms) return;
            delay(10);
        }
        
        uint8_t payload[header.len];
        client.readBytes(payload, header.len);

        uint32_t calculated_crc = crc32_le(0, payload, header.len);
        if (calculated_crc != header.crc32) {
            client.printf("NACK_CRC_%u", header.seq); 
            gateway_file.close();
            return;
        }

        // Write directly to rebuilt file
        if (gateway_file) {
            gateway_file.write(payload, header.len);
        }

        // Forward to Target
        pkt.type = MSG_TYPE_CHUNK;
        pkt.data_len = sizeof(FirmwareHeader) + header.len;
        memcpy(pkt.data, &header, sizeof(FirmwareHeader));
        memcpy(pkt.data + sizeof(FirmwareHeader), payload, header.len);
        
        if (!send_to_target_with_retry((uint8_t*)&pkt, sizeof(pkt.type) + sizeof(pkt.data_len) + pkt.data_len, header.seq)) {
             Serial.printf("\n❌ Target did not ACK chunk %u.\n", header.seq);
             client.printf("TARGET_FAIL_%u", header.seq);
             return; 
        }

        chunks_received++;
        Serial.printf("✅ Gateway: Forwarded chunk %u / %u\n", chunks_received, total_chunks);
        client.printf("ACK_%u", header.seq);
    }

    Serial.println("\n✅ All chunks received and forwarded successfully!");
    gateway_file.close();
    
    if (verifySHA256(SD, fw_path + "/rebuilt.bin", expected_sha)) {
        client.print("SUCCESS: FIRMWARE VALID");
        finalizeUpdate(fw_path + "/rebuilt.bin", incoming_version);
    } else {
        client.print("ERROR: SHA256 MISMATCH");
    }
}

void handleTargetData() {
    if (target_rx_packet.type == MSG_TYPE_META) {
        String json_str = String((char*)target_rx_packet.data, target_rx_packet.data_len);
        DynamicJsonDocument doc(1024);
        DeserializationError error = deserializeJson(doc, json_str);
        if (!error) {
            current_fw_id = doc["fw_id"];
            expected_total_chunks = doc["total_chunks"];
            current_expected_sha = doc["sha256"].as<String>();
            incoming_version = doc["version"] | 0;
            target_chunks_received = 0;
            target_expected_seq = 0;
            
            String fw_path = "/fw/" + String(current_fw_id, HEX);
            if (!SD.exists("/fw")) SD.mkdir("/fw");
            if (SD.exists(fw_path)) deleteDirectory(SD, fw_path);
            SD.mkdir(fw_path);
            
            if (target_file) target_file.close();
            target_file = SD.open(fw_path + "/rebuilt.bin", FILE_WRITE);
            
            Serial.printf("Target: Metadata received. Version: %u, Chunks: %u\n", incoming_version, expected_total_chunks);
        }
        
        EspNowAck ack = {MSG_TYPE_ACK, 0xFFFFFFFF};
        esp_now_send(gateway_mac_addr, (uint8_t*)&ack, sizeof(ack));
    } 
    else if (target_rx_packet.type == MSG_TYPE_CHUNK) {
        FirmwareHeader header;
        memcpy(&header, target_rx_packet.data, sizeof(FirmwareHeader));
        
        uint8_t* payload = target_rx_packet.data + sizeof(FirmwareHeader);
        uint32_t calc_crc = crc32_le(0, payload, header.len);
        
        if (calc_crc == header.crc32) {
            if (header.seq == target_expected_seq && target_file) {
                target_file.write(payload, header.len);
                target_expected_seq++;
                target_chunks_received++;
                Serial.printf("Target: Received chunk %u / %u\n", target_chunks_received, expected_total_chunks);
            }
            EspNowAck ack = {MSG_TYPE_ACK, header.seq};
            esp_now_send(gateway_mac_addr, (uint8_t*)&ack, sizeof(ack));
        } else {
            Serial.println("\n❌ Target: CRC mismatch on chunk " + String(header.seq));
        }
    }
    
    target_has_data = false;
    
    if (expected_total_chunks > 0 && target_chunks_received == expected_total_chunks) {
        if (target_file) target_file.close();
        Serial.println("\n✅ Target: All chunks received!");
        String fw_path = "/fw/" + String(current_fw_id, HEX);
        if (verifySHA256(SD, fw_path + "/rebuilt.bin", current_expected_sha)) {
            finalizeUpdate(fw_path + "/rebuilt.bin", incoming_version);
        }
    }
}

void finalizeUpdate(String rebuilt_path, uint32_t version) {
    String final_rebuilt = "/fw/fw_v" + String(version) + ".bin";
    if (SD.exists(final_rebuilt)) SD.remove(final_rebuilt);
    SD.rename(rebuilt_path, final_rebuilt);
    
    if (performOTAUpdate(SD, final_rebuilt)) {
        uint32_t old_version = 0;
        nvs_get_u32(my_nvs_handle, "current_version", &old_version);
        
        // Save NVS States
        nvs_set_u32(my_nvs_handle, "rollback_version", old_version);
        nvs_set_u32(my_nvs_handle, "current_version", version);
        nvs_set_u8(my_nvs_handle, "ota_pending_verify", 1);
        nvs_set_u8(my_nvs_handle, "ota_boot_fails", 0);
        nvs_commit(my_nvs_handle);
        
        Serial.println("🎉 Update successfully completed. Rebooting to Normal App in 2 seconds...");
        delay(2000);
        ESP.restart();
    }
}

bool verifySHA256(fs::FS &fs, const String& rebuilt_path, const String& expected_sha) {
  Serial.println("\n--- Verifying Firmware SHA256 ---");
  String calculated_sha = calculateFileSHA256(fs, rebuilt_path);
  if (expected_sha.equalsIgnoreCase(calculated_sha)) {
    Serial.println("🎉 SUCCESS! SHA256 hashes match.");
    return true;
  } else {
    Serial.println("❌ ERROR! SHA256 hashes DO NOT match.");
    return false;
  }
}

String calculateFileSHA256(fs::FS &fs, const String& path) {
  File file = fs.open(path, FILE_READ);
  if (!file) return "Failed";

  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts_ret(&ctx, 0); 

  uint8_t buffer[512];
  while (file.available()) {
    size_t bytes_read = file.read(buffer, sizeof(buffer));
    mbedtls_sha256_update_ret(&ctx, buffer, bytes_read);
  }
  
  uint8_t hash[32];
  mbedtls_sha256_finish_ret(&ctx, hash);
  mbedtls_sha256_free(&ctx);
  file.close();
  
  char hash_str[65];
  for (int i = 0; i < sizeof(hash); i++) {
    sprintf(hash_str + (i * 2), "%02x", hash[i]);
  }
  return String(hash_str);
}

void deleteDirectory(fs::FS &fs, const String &path) {
  File root = fs.open(path);
  if (!root || !root.isDirectory()) return;
  File file = root.openNextFile();
  while(file){
    fs.remove(path + "/" + file.name());
    file = root.openNextFile();
  }
  fs.rmdir(path);
}

bool performOTAUpdate(fs::FS &fs, const String& path) {
    Serial.println("--- Starting OTA Flashing ---");
    File file = fs.open(path, FILE_READ);
    if (!file) {
        Serial.println("❌ Failed to open file for flashing.");
        return false;
    }
    
    size_t fileSize = file.size();
    if (!Update.begin(fileSize)) {
        Update.printError(Serial);
        file.close();
        return false;
    }
    
    Serial.println("Flashing Firmware...");
    size_t written = Update.writeStream(file);
    if (written == fileSize) {
        Serial.println("✅ Written : " + String(written) + " successfully");
    } else {
        Serial.println("❌ Written only : " + String(written) + "/" + String(fileSize));
    }
    
    if (Update.end()) {
        if (Update.isFinished()) {
            file.close();
            return true;
        } else {
            Serial.println("❌ Update not finished? Something went wrong!");
        }
    } else {
        Update.printError(Serial);
    }
    file.close();
    return false;
}
