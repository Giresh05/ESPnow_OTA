#include <Arduino.h>
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_ota_ops.h>

// --- Configuration ---
const int TRAPDOOR_BUTTON_PIN = 4; // Connect this pin to GND to manually force rollback

void setup() {
    Serial.begin(115200);
    delay(1000);
    Serial.println("\n--- Normal App Booting ---");

    // 1. Initialize NVS
    esp_err_t init_err = nvs_flash_init();
    Serial.printf("NVS Init Result: %d\n", init_err);
    if (init_err == ESP_ERR_NVS_NO_FREE_PAGES || init_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        Serial.println("WARNING: NVS partition was full or version mismatch! ERASING NVS...");
        nvs_flash_erase();
        nvs_flash_init();
    }
    
    nvs_handle_t my_nvs_handle;
    esp_err_t err = nvs_open("storage", NVS_READWRITE, &my_nvs_handle);
    Serial.printf("NVS Open Result: %d\n", err);
    
    // 2. Check OTA Status and Crash Counter
    if (err == ESP_OK) {
        uint8_t pending_verify = 0;
        esp_err_t get_err = nvs_get_u8(my_nvs_handle, "pending_verify", &pending_verify);
        Serial.printf("NVS Get 'pending_verify' Result: %d, Value: %d\n", get_err, pending_verify);
        
        if (pending_verify == 1) {
            Serial.println("First boot after OTA detected!");
            
            uint8_t boot_fails = 0;
            nvs_get_u8(my_nvs_handle, "boot_fails", &boot_fails);
            boot_fails++;
            
            nvs_set_u8(my_nvs_handle, "boot_fails", boot_fails);
            nvs_commit(my_nvs_handle);
            
            Serial.printf("Boot attempt: %d / 3\n", boot_fails);
            
            if (boot_fails >= 3) {
                Serial.println("❌ Too many boot failures! Rolling back to Updater App...");
                const esp_partition_t *updater = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
                if (updater != NULL) {
                    esp_ota_set_boot_partition(updater);
                    ESP.restart();
                } else {
                    Serial.println("❌ Could not find Updater partition!");
                }
            }
        }
    }

    // 3. Physical Trapdoor Check (Hold button on boot to force rollback)
    pinMode(TRAPDOOR_BUTTON_PIN, INPUT_PULLUP);
    if (digitalRead(TRAPDOOR_BUTTON_PIN) == LOW) {
        Serial.println("Manual hardware rollback triggered!");
        const esp_partition_t *updater = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
        if (updater != NULL) {
            esp_ota_set_boot_partition(updater);
            ESP.restart();
        }
    }

    // ==========================================
    // PUT YOUR NORMAL APP INITIALIZATION HERE
    // ==========================================
    Serial.println("Initializing Normal App functions...");
    
    // --- INTENTIONAL CRASH ---
    Serial.println("Simulating a severe crash...");
    delay(500);
    ESP.restart(); 
    // -------------------------
    
    // ==========================================
    
    // 4. THE HANDSHAKE: We survived setup() without crashing!
    if (err == ESP_OK) {
        uint8_t pending_verify = 0;
        nvs_get_u8(my_nvs_handle, "pending_verify", &pending_verify);
        
        if (pending_verify == 1) {
            Serial.println("✅ App initialized successfully. Handshake complete.");
            nvs_set_u8(my_nvs_handle, "pending_verify", 0);
            nvs_set_u8(my_nvs_handle, "boot_fails", 0);
            nvs_commit(my_nvs_handle);
        }

        nvs_close(my_nvs_handle);
    }
    
    Serial.println("--- Normal App Running ---");
}

void loop() {
    // Check for Manual Software Trapdoor (e.g., sending 'U' over serial)
    if (Serial.available()) {
        char c = Serial.read();
        if (c == 'U' || c == 'u') {
            Serial.println("Manual software rollback triggered via Serial!");
            const esp_partition_t *updater = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
            if (updater != NULL) {
                esp_ota_set_boot_partition(updater);
                ESP.restart();
            }
        }
    }
    
    // ==========================================
    // readSensors();
    // publishMqtt();
}
