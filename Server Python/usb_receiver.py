import serial
import time
import json
import requests
import re

SERIAL_PORT = 'COM'  # Set to active COM port
BAUD_RATE = 115200
SERVER_URL = 'http://127.0.0.1:5000/upload'

# Strict BSSID/MAC Address Regex Verification
BSSID_REGEX = re.compile(r'^([0-9A-Fa-f]{2}[:-]){5}([0-9A-Fa-f]{2})$')

def sanitize_string(input_str, max_len=64):
    """Sanitizes user/device-supplied strings (SSIDs, Mob Names).
    Strips raw SQL control characters, control bytes, and truncates length.
    """
    if not isinstance(input_str, str):
        return "UNKNOWN"
    # Remove single quotes, backslashes, semicolons, and non-printable characters
    clean_str = re.sub(r"[';\x00-\x1f\x7f-\xff]", "", input_str)
    return clean_str.strip()[:max_len]

def validate_and_sanitize_payload(data):
    """Rigidly validates JSON fields and types to prevent bad data 
    or SQL injection vectors from reaching Flask/SQLite.
    """
    if not isinstance(data, dict):
        return None

    # Sanitize top-level metadata
    clean_payload = {
        "timestamp": int(data.get("timestamp", 0)),
        "mode": sanitize_string(data.get("mode", "UNKNOWN")),
        "floor": int(data.get("floor", 1)),
        "level": int(data.get("level", 1)),
        "steps": int(data.get("steps", 0)),
        "wifi_encounters": [],
        "ble_janitors": []
    }

    # Process and sanitize Wi-Fi encounters
    for ap in data.get("wifi_encounters", []):
        if not isinstance(ap, dict):
            continue
        
        bssid = str(ap.get("bssid", "")).strip()
        if not BSSID_REGEX.match(bssid):
            continue  # Drop malformed BSSIDs completely

        clean_payload["wifi_encounters"].append({
            "bssid": bssid.upper(),
            "essid": sanitize_string(ap.get("essid", "HIDDEN_SSID")),
            "rssi": int(ap.get("rssi", -99)),
            "security": sanitize_string(ap.get("security", "UNKNOWN")),
            "steps": int(ap.get("steps", 0)),
            "xp": int(ap.get("xp", 0)),
            "status": sanitize_string(ap.get("status", "UNKNOWN"))
        })

    # Process and sanitize BLE encounters
    for mob in data.get("ble_janitors", []):
        if not isinstance(mob, dict):
            continue
        
        mac = str(mob.get("mac", "")).strip()
        if not BSSID_REGEX.match(mac):
            continue  # Drop malformed MACs completely

        clean_payload["ble_janitors"].append({
            "mac": mac.upper(),
            "name": sanitize_string(mob.get("name", "Dungeon Shadow")),
            "rssi": int(mob.get("rssi", -99)),
            "steps": int(mob.get("steps", 0)),
            "xp": int(mob.get("xp", 0))
        })

    return clean_payload


print(f"[*] Opening {SERIAL_PORT} @ {BAUD_RATE} baud...")

try:
    ser = serial.Serial(SERIAL_PORT, BAUD_RATE, timeout=0.1)
    print(f"[SUCCESS] Connected to {SERIAL_PORT}!")
except Exception as e:
    print(f"[ERROR] Could not open port: {e}")
    print(" -> Ensure Arduino Serial Monitor and Putty are closed.")
    exit()

ser.reset_input_buffer()
print("[*] Hands-free offloader active. Listening for logs...")

last_dump_time = 0
dump_acknowledged = False

while True:
    try:
        now = time.time()

        # Send 'DUMP\n' every 1 second until the CYD responds
        if not dump_acknowledged and (now - last_dump_time > 1.0):
            ser.write(b"DUMP\n")
            ser.flush()
            last_dump_time = now

        if ser.in_waiting > 0:
            raw_bytes = ser.readline()
            line = raw_bytes.decode('utf-8', errors='replace').strip()

            if not line:
                continue

            print(f"[RAW COM]: {line}")

            # 1. Check for handoff ACK from ESP32
            if "Remote DUMP command received" in line or "Starting USB Log Dump" in line:
                dump_acknowledged = True
                print("\n[>>> OFF-LOAD STARTED <<<]\n")

            if "--- END OF LOG DUMP ---" in line:
                print("\n[>>> OFF-LOAD COMPLETE <<<]\n")
                dump_acknowledged = False  # Reset for future dumps

            # 2. Extract, sanitize, and validate JSON payloads safely
            if line.startswith('{') and line.endswith('}'):
                try:
                    raw_payload = json.loads(line)
                    sanitized_payload = validate_and_sanitize_payload(raw_payload)

                    if sanitized_payload:
                        res = requests.post(SERVER_URL, json=sanitized_payload, timeout=2)
                        print(f"   └──> [Flask Upload]: HTTP {res.status_code}")
                    else:
                        print("   └──> [Validation Error]: Payload failed schema checks.")

                except json.JSONDecodeError:
                    print("   └──> [Parse Error]: Malformed JSON packet.")
                except Exception as req_err:
                    print(f"   └──> [Flask Error]: {req_err}")

    except KeyboardInterrupt:
        print("\n[*] Receiver stopped.")
        break
    except Exception as e:
        print(f"[ERROR]: {e}")