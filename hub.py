import socket
import os
import struct
import zlib
import hashlib
import time
import json
import threading
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

# --- Configuration ---
ESP32_IP = "192.168.4.1"
ESP32_PORT = 5000
CHUNK_SIZE = 200
HEADER_FORMAT = "<IIIHI"

def calculate_sha256(filepath):
    sha256_hash = hashlib.sha256()
    with open(filepath, "rb") as f:
        for byte_block in iter(lambda: f.read(4096), b""):
            sha256_hash.update(byte_block)
    return sha256_hash.hexdigest()

class OTAApp:
    def __init__(self, root):
        self.root = root
        self.root.title("ESP32 Dual-Boot OTA Hub")
        self.root.geometry("550x400")
        
        # Title Label
        tk.Label(root, text="ESP-NOW Firmware OTA Transmitter", font=("Arial", 14, "bold")).pack(pady=10)
        
        # Firmware File Selection
        frame_file = tk.Frame(root)
        frame_file.pack(pady=10, padx=20, fill="x")
        
        tk.Label(frame_file, text="Firmware File:").pack(side="left")
        self.file_path_var = tk.StringVar(value="firmware.bin")
        tk.Entry(frame_file, textvariable=self.file_path_var, width=45).pack(side="left", padx=5)
        tk.Button(frame_file, text="Browse", command=self.browse_file).pack(side="left")
        
        # Version Number Input
        frame_version = tk.Frame(root)
        frame_version.pack(pady=10, padx=20, fill="x")
        
        tk.Label(frame_version, text="Firmware Version (integer):").pack(side="left")
        self.version_var = tk.StringVar(value="1")
        tk.Entry(frame_version, textvariable=self.version_var, width=10).pack(side="left", padx=5)
        
        # Start Button
        self.start_btn = tk.Button(root, text="🚀 Start OTA Transfer", font=("Arial", 12, "bold"), bg="#4CAF50", fg="white", command=self.start_transfer_thread)
        self.start_btn.pack(pady=15)
        
        # Progress Bar
        self.progress_var = tk.DoubleVar()
        self.progress_bar = ttk.Progressbar(root, variable=self.progress_var, maximum=100)
        self.progress_bar.pack(fill="x", padx=20, pady=5)
        
        # Status Label
        self.status_label = tk.Label(root, text="Ready. Ensure you are connected to 'ESP32_Firmware_AP'.", fg="blue")
        self.status_label.pack(pady=5)
        
        # Log Box
        self.log_box = tk.Text(root, height=10, state='disabled', bg="#f4f4f4")
        self.log_box.pack(padx=20, pady=5, fill="both", expand=True)
        
    def log(self, message):
        self.log_box.config(state='normal')
        self.log_box.insert(tk.END, message + "\n")
        self.log_box.see(tk.END)
        self.log_box.config(state='disabled')
        self.status_label.config(text=message)
        self.root.update_idletasks()

    def browse_file(self):
        filename = filedialog.askopenfilename(title="Select Firmware Bin", filetypes=[("BIN Files", "*.bin"), ("All Files", "*.*")])
        if filename:
            self.file_path_var.set(filename)

    def start_transfer_thread(self):
        filepath = self.file_path_var.get()
        if not os.path.exists(filepath):
            messagebox.showerror("Error", f"Firmware file not found:\n{filepath}")
            return
            
        try:
            version = int(self.version_var.get())
        except ValueError:
            messagebox.showerror("Error", "Version must be an integer (e.g., 1, 2, 3)")
            return
            
        self.start_btn.config(state="disabled")
        self.progress_var.set(0)
        self.log_box.config(state='normal')
        self.log_box.delete('1.0', tk.END)
        self.log_box.config(state='disabled')
        
        # Run transfer in background thread to prevent GUI freezing
        threading.Thread(target=self.transfer_firmware, args=(filepath, version), daemon=True).start()

    def transfer_firmware(self, filepath, version):
        try:
            self.log("--- Starting Firmware Transfer ---")
            file_size = os.path.getsize(filepath)
            total_chunks = (file_size + CHUNK_SIZE - 1) // CHUNK_SIZE
            firmware_sha256 = calculate_sha256(filepath)
            fw_id = int(time.time())
            
            self.log(f"Path: {filepath}")
            self.log(f"Size: {file_size} bytes")
            self.log(f"Chunks: {total_chunks}")
            self.log("Connecting to ESP32_Firmware_AP...")
            
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
                s.settimeout(10) # 10 second timeout for connection
                try:
                    s.connect((ESP32_IP, ESP32_PORT))
                    self.log("✅ Connected to ESP32!")
                except Exception as e:
                    self.log(f"❌ Connection failed: {e}")
                    self.log("Are you connected to the ESP32_Firmware_AP WiFi network?")
                    self.start_btn.config(state="normal")
                    return
                
                s.settimeout(None) # Remove timeout for the actual transfer
                
                # Send Metadata
                metadata = {
                    "fw_id": fw_id,
                    "total_chunks": total_chunks,
                    "sha256": firmware_sha256,
                    "version": version
                }
                metadata_json = json.dumps(metadata)
                s.sendall(len(metadata_json).to_bytes(4, 'little') + metadata_json.encode('utf-8'))
                
                response = s.recv(1024).decode('utf-8')
                if response != "META_OK":
                    self.log(f"❌ ESP32 failed to prepare. Response: {response}")
                    self.start_btn.config(state="normal")
                    return
                    
                self.log("✅ ESP32 ready. Sending chunks...")
                
                with open(filepath, "rb") as f:
                    for seq in range(total_chunks):
                        payload = f.read(CHUNK_SIZE)
                        if not payload: break
                        
                        payload_len = len(payload)
                        payload_crc = zlib.crc32(payload)
                        header = struct.pack(HEADER_FORMAT, fw_id, seq, total_chunks, payload_len, payload_crc)
                        s.sendall(header + payload)
                        
                        try:
                            ack = s.recv(1024).decode('utf-8')
                            if ack != f"ACK_{seq}":
                                self.log(f"❌ Failed at chunk {seq}. Received: {ack}")
                                self.start_btn.config(state="normal")
                                return
                        except Exception as e:
                            self.log(f"❌ Connection lost during chunk {seq}.")
                            self.start_btn.config(state="normal")
                            return
                            
                        # Update progress efficiently
                        progress_pct = ((seq + 1) / total_chunks) * 100
                        if seq % 10 == 0 or seq == total_chunks - 1:
                            self.progress_var.set(progress_pct)
                            self.status_label.config(text=f"Sending: {progress_pct:.1f}% ({seq+1}/{total_chunks})")
                            self.root.update_idletasks()
                
                self.log("✅ Firmware transfer complete.")
                self.log("⏳ Waiting for ESP32 to rebuild and verify...")
                self.log("(This may take 5-10 seconds)")
                
                s.settimeout(30) # Allow up to 30 seconds for rebuild verification
                try:
                    final_result = s.recv(1024).decode('utf-8')
                    self.log(f"🎉 ESP32 Final Result: {final_result}")
                    messagebox.showinfo("Success", f"Update Completed!\nESP32 Response: {final_result}")
                except Exception as e:
                    self.log("❌ Timeout waiting for final verification.")
                
        except Exception as e:
            self.log(f"❌ Unexpected error: {e}")
        finally:
            self.start_btn.config(state="normal")

if __name__ == "__main__":
    root = tk.Tk()
    app = OTAApp(root)
    root.mainloop()