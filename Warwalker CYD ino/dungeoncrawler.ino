#include <WiFi.h>
#include <SD.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <NimBLEDevice.h>
#include <set>
#include <nvs_flash.h>
#include "soc/soc_caps.h"
#include "soc/rtc_cntl_reg.h"


// ==========================================
// 1. HARDWARE PIN DEFINITIONS & INSTANCES
// ==========================================
#define BOOT_BTN_PIN    0      // Built-in Boot button on CYD
#define SD_CS_PIN       5      // MicroSD Chip Select on CYD
#define TFT_BL          21     // CYD Backlight Pin

// I2C re-mapped to SPI Header Pins (Green & Red Wires)
#define MPU_SDA_PIN     27     // IO27(CS)   -> MPU6050 SDA
#define MPU_SCL_PIN     23     // IO23(MOSI) -> MPU6050 SCL

TFT_eSPI tft = TFT_eSPI();
Adafruit_MPU6050 mpu;

// Deduplication tracking sets
std::set<String> seenWiFiBSSIDs;
std::set<String> seenBLEMACs;

// ==========================================
// 2. CONFIGURATION & STATE VARIABLES
// ==========================================
const char* HOME_SSID   = "";
const char* HOME_PASS   = "";
const char* SERVER_URL  = "http://192.168.00.00:5000/upload"; // PC Flask IP

// BLE Deferred Startup Control
bool bleInitialized     = false;
unsigned long startTime = 0;

// ==========================================
// Gameplay & RPG Stats
// ==========================================
unsigned long heroXP       = 0;
int heroLevel             = 1;
int currentFloor          = 1;
int totalAPSlain          = 0;
int totalBLESlain         = 0;
int totalSteps            = 0;
String latestEncounter    = "None";
int scanState             = 0; // Tracks scan turn: 0 = Wi-Fi, 1 = BLE

// Non-blocking loop timers
unsigned long lastStepCheck = 0;
unsigned long lastRadioScan = 0;

const unsigned long STEP_INTERVAL  = 20;  // Poll accelerometer every 100ms
const unsigned long RADIO_INTERVAL = 2500; // Run Wi-Fi/BLE scan every 2.5s

// ==========================================
// SD Card State Management (Zone 2)
// Place this right below your variables above!
// ==========================================
void savePlayerState() {
  StaticJsonDocument<256> doc;
  doc["level"] = heroLevel;
  doc["xp"]    = heroXP;
  doc["apSlain"] = totalAPSlain;
  doc["slain"] = totalBLESlain;
  doc["steps"]   = totalSteps;

  File statsFile = SD.open("/player_stats.json", FILE_WRITE);
  if (!statsFile) {
    Serial.println("[SD ERROR] Failed to open /player_stats.json for writing!");
    return;
  }

  if (serializeJson(doc, statsFile) == 0) {
    Serial.println("[SD ERROR] Failed to write JSON to /player_stats.json!");
  } else {
    Serial.println("[SYSTEM] Progress saved to SD card.");
  }
  statsFile.close();
}

void loadPlayerState() {
  if (!SD.exists("/player_stats.json")) {
    Serial.println("[SD] No save file found. Initializing /player_stats.json...");
    savePlayerState(); // Create initial baseline file
    return;
  }

  File statsFile = SD.open("/player_stats.json", FILE_READ);
  if (!statsFile) {
    Serial.println("[SD ERROR] Failed to open /player_stats.json for reading!");
    return;
  }

  StaticJsonDocument<256> doc;
  DeserializationError error = deserializeJson(doc, statsFile);
  statsFile.close();

  if (error) {
    Serial.println("[SD ERROR] Corrupted /player_stats.json, starting fresh.");
    return;
  }

  heroLevel     = doc["level"] | 1;
  heroXP        = doc["xp"]    | 0;
  totalAPSlain  = doc["apSlain"] | 0;
  totalBLESlain = doc["slain"] | 0;
  totalSteps    = doc["steps"]   | 0;

  Serial.printf("[SYSTEM] Restored Progress: Level %d | XP %lu | Slain %d\n", 
                heroLevel, heroXP, totalBLESlain);
}
// MPU6050 Pedometer Calibration
float accelThreshold      = 12.5; // Acceleration spike threshold (m/s^2)
bool stepTaken            = false;
unsigned long lastStepTime = 0;

// Function Declarations
void offloadLogsToHomeServer();
void checkPhysicalSteps();
void initBLEIfNeeded();
void runScanAndLog();
void checkFloorProgression();
int getStepsRequiredForFloor(int targetFloor);
int getRequiredLevelForFloor(int targetFloor);
int getHeroLevel(unsigned long xp);
String getBLEVendorMob(NimBLEAdvertisedDevice device, String macAddr);
void drawHUDFrame();
void updateHUD();

// ==========================================
// 2. HELPER FUNCTIONS
// ==========================================

void dumpLogsOverUSB() {
  Serial.println("[SYSTEM] Starting USB Log Dump...");
  
  if (!SD.exists("/dungeon_walks.jsonl")) {
    Serial.println("[SD ERROR] /CRAWLER.LOG not found!");
    return;
  }

  File logFile = SD.open("/dungeon_walks.jsonl", FILE_READ);
  if (!logFile) {
    Serial.println("[SD ERROR] Failed to open /dungeon_walks.jsonl for reading!");
    return;
  }

  Serial.println("--- START OF LOG DUMP ---");
  while (logFile.available()) {
    String line = logFile.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      Serial.println(line); // Stream line to Python
      Serial.flush();       // Force bytes through USB immediately
    }
  }
  logFile.close();
  Serial.println("--- END OF LOG DUMP ---");
}
// ==========================================
// HELPER FUNCTION FOR HANDS-FREE SERIAL DUMP
// ==========================================
void checkSerialForDump() {
  if (Serial.available() > 0) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "DUMP") {
      Serial.println("[SYSTEM] Remote DUMP command received over USB!");
      dumpLogsOverUSB();
      delay(1000);
    }
  }
}
/// Level up math
void checkLevelUp() {
  int calculatedLevel = 1 + (heroXP / 1000); // Every 1000 XP = 1 Level
  if (calculatedLevel > heroLevel) {
    heroLevel = calculatedLevel;
    
    // Level Up Screen Banner
    tft.fillScreen(TFT_BLACK);
    tft.drawRect(5, 5, 310, 230, TFT_GREEN);
    tft.setCursor(40, 70);
    tft.setTextColor(TFT_GREEN, TFT_BLACK);
    tft.setTextSize(3);
    tft.println("LEVEL UP!");
    
    tft.setCursor(40, 120);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setTextSize(2);
    tft.printf("HERO IS NOW LEVEL %d", heroLevel);
    
    delay(2000);
    drawHUDFrame();
  }
}




// ==========================================
// 3. SETUP (SAFE BOOTUP SEQUENCE)
// ==========================================
void setup() {
   // Disable hardware brownout detector to prevent voltage-dip resets
   WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  
   // 1. Serial Debug
   Serial.begin(115200);
   delay(1000); 
   Serial.println("\n--- CYD CRAWLER STARTING ---");
  
   // Record boot timestamp for deferred BLE initialization
   startTime = millis();

   // 2. Hardware Pin Setup
   pinMode(TFT_BL, OUTPUT);
   digitalWrite(TFT_BL, HIGH); 
   
   pinMode(BOOT_BTN_PIN, INPUT_PULLUP);
   pinMode(SD_CS_PIN, OUTPUT);
   digitalWrite(SD_CS_PIN, HIGH);

   // 3. Initialize NVS Flash (Required by NimBLE Stack)
   esp_err_t ret = nvs_flash_init();
   if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
       ESP_ERROR_CHECK(nvs_flash_erase());
       ret = nvs_flash_init();
   }
   ESP_ERROR_CHECK(ret);

   // 4. Pre-allocate NimBLE Stack (Prevents mid-loop memory crash)
   NimBLEDevice::init("CYD_Crawler");
   NimBLEScan* pBLEScan = NimBLEDevice::getScan();
   pBLEScan->setActiveScan(false);
   pBLEScan->setInterval(100);
   pBLEScan->setWindow(99);

   // 5. Initialize Display
   tft.init();
   tft.setRotation(1);
   tft.fillScreen(TFT_BLACK);

   // 6. Initialize MicroSD Card FIRST (Moved up before checking offload)
   if (!SD.begin(SD_CS_PIN)) {
     Serial.println("[SD] Initialization failed!");
   } else {
     Serial.println("[SD] Ready.");

      // LOAD SAVED PLAYER PROGRESS FROM SD CARD HERE!
     loadPlayerState();

   }

   // 7. Check for Hands-Free Serial DUMP or Physical BOOT Button
   checkSerialForDump();

   // 8. Initialize MPU6050
   Wire.begin(MPU_SDA_PIN, MPU_SCL_PIN);
   Wire.setTimeOut(1000);
   if (!mpu.begin(0x68, &Wire)) {
     Serial.println("[MPU] MPU6050 not found on GPIO 27 & 23!");
   } else {
     mpu.setAccelerometerRange(MPU6050_RANGE_4_G);
     mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);
     Serial.println("[MPU] MPU6050 initialized successfully.");
   }

   // 9. Passive Wi-Fi Setup with Lower Transmit Power
   WiFi.mode(WIFI_STA);
   WiFi.disconnect();
   WiFi.setTxPower(WIFI_POWER_11dBm);

   Serial.println("[SYSTEM] Setup complete. BLE on standby...");
   drawHUDFrame();
   delay(10);
}
// ==========================================
// 4. MAIN LOOP
// ==========================================
void loop() {
  unsigned long currentMillis = millis();

  // 1. Process Physical Step Detector (Every 100ms)
  if (currentMillis - lastStepCheck >= STEP_INTERVAL) {
    lastStepCheck = currentMillis;
    checkPhysicalSteps(); 
  }

  // 2. Execute Wi-Fi & BLE scan cycle (Every 2.5s)
  if (currentMillis - lastRadioScan >= RADIO_INTERVAL) {
    lastRadioScan = currentMillis;
    runScanAndLog();
    checkFloorProgression();
    updateHUD();
  }

  // 3. Check for hands-free USB offload dump
  checkSerialForDump();
}
// ==========================================
// 5. MPU6050 PHYSICAL PEDOMETER ENGINE
// ==========================================
void checkPhysicalSteps() {
  sensors_event_t a, g, temp;
  mpu.getEvent(&a, &g, &temp);

  float totalAccel = sqrt(a.acceleration.x * a.acceleration.x + 
                          a.acceleration.y * a.acceleration.y + 
                          a.acceleration.z * a.acceleration.z);

  float accelDelta = abs(totalAccel - 9.81);

  static unsigned long lastStepTime = 0;
  
  // Set to 0.9 for sensitive physical step detection
  if (accelDelta > 0.6 && (millis() - lastStepTime > 280)) {
    totalSteps++;
    heroXP += 1;
    latestEncounter = "STEP TAKEN! (+1 XP)";
    lastStepTime = millis();
  }
}

// ==========================================
// 6. DEFERRED BLE INITIALIZATION
// ==========================================
void initBLEIfNeeded() {
  if (bleInitialized) return;

  // Trigger: 10 steps taken OR 10 seconds elapsed
  if (totalSteps >= 10 || (millis() - startTime > 10000)) {
    Serial.println("[BLE] Standby condition met. Enabling BLE scanner...");
    
    // Safety Guard: Check if NimBLE is initialized before calling init()
    if (!NimBLEDevice::getInitialized()) {
      NimBLEDevice::init("CYD_Crawler");
      NimBLEScan* pBLEScan = NimBLEDevice::getScan();
      pBLEScan->setActiveScan(false);
      pBLEScan->setInterval(100);
      pBLEScan->setWindow(99);
    }
    
    bleInitialized = true;
    Serial.println("[BLE] BLE Ready for scanning passes.");
  }
}

// ==========================================
// 7. BLE VENDOR / SENTINEL RESOLVER
// ==========================================
String getBLEVendorMob(NimBLEAdvertisedDevice device, String macAddr) {
  String devName = device.getName().c_str();

  // --- BOSS CLASS ---
  if (devName.startsWith("Flock") || devName.startsWith("Ext_") || devName.indexOf("FS_") != -1) {
    return "Flock Sentinel [BOSS]";
  }

  // --- VENDOR MONSTER MANUAL ---
  if (device.haveManufacturerData()) {
    std::string data = device.getManufacturerData();
    if (data.length() >= 2) {
      uint16_t companyId = (uint8_t)data[1] << 8 | (uint8_t)data[0];
      switch (companyId) {
        case 0x004C: return "Apple iSprite";
        case 0x0075: return "Samsung Slime";
        case 0x00E0: return "Google Pixel Pixie";
        case 0x02D1: return "Tile Beacon Grub";
        case 0x0087: return "Garmin Automaton";
        case 0x0006: return "Micro-Soft Kobold";
        case 0x0059: return "Nordic Shadow-Caster";
        case 0x00D2: return "Dialog Wandering Soul";
      }
    }
  }

  // Named consumer devices become Named Minions
  if (devName.length() > 0) return devName + " [Minion]";
  
  // Generic Unknown BLE
  return "Dungeon Shadow";
}

// ==========================================
// 8. WI-FI + BLE SCANNER & SD LOGGING
// ==========================================
void runScanAndLog() {
  initBLEIfNeeded();

  DynamicJsonDocument doc(4096);
  doc["timestamp"] = millis();
  doc["mode"]      = "PEDOMETER_ONLY";
  doc["floor"]     = currentFloor;
  doc["level"]     = heroLevel;
  doc["steps"]     = totalSteps;

  // --- A. WI-FI SCAN (DUNGEON GUARDS / TRAPS) ---
  JsonArray wifiArray = doc.createNestedArray("wifi_encounters");
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; ++i) {
    String bssid = WiFi.BSSIDstr(i);
    String ssid = WiFi.SSID(i);
    int rssi = WiFi.RSSI(i);
    String sec = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN) ? "OPEN" : "SECURE";

    JsonObject ap = wifiArray.createNestedObject();
    ap["bssid"]    = bssid;
    ap["essid"]    = ssid;
    ap["rssi"]     = rssi;
    ap["security"] = sec;
    ap["steps"]    = totalSteps;

    if (seenWiFiBSSIDs.find(bssid) == seenWiFiBSSIDs.end()) {
      seenWiFiBSSIDs.insert(bssid);
      totalAPSlain++;

      if (sec == "OPEN") {
        heroXP += 100; // Bonus XP for Open Wi-Fi Trap
        ap["xp"] = 100;
        ap["status"] = "SLAIN";
        latestEncounter = "TRAP DETECTED: " + (ssid.length() > 0 ? ssid : bssid);
      } else {
        heroXP += 50; // Standard AP
        ap["xp"] = 50;
        ap["status"] = "SLAIN";
        latestEncounter = "AP: " + (ssid.length() > 0 ? ssid : bssid);
      }
    } else {
      ap["xp"] = 0;
      ap["status"] = "CORPSE";
    }
  }
  WiFi.scanDelete();
// Catch any serial offload command BEFORE execution blocks on BLE
checkSerialForDump();


if (bleInitialized) {
  // Re-create or fetch your JSON array scope cleanly here
  JsonArray bleArray = doc.createNestedArray("ble_janitors");
  NimBLEScan* pBLEScan = NimBLEDevice::getScan();
  NimBLEScanResults bleResults = pBLEScan->start(1, false);

  for (int i = 0; i < bleResults.getCount(); i++) {
    NimBLEAdvertisedDevice device = bleResults.getDevice(i);
    String mac = device.getAddress().toString().c_str();
    int rssi = device.getRSSI();
    String mobName = getBLEVendorMob(device, mac);

    JsonObject mob = bleArray.createNestedObject();
    mob["mac"]  = mac;
    mob["rssi"] = rssi;
    mob["steps"] = totalSteps;

    if (seenBLEMACs.find(mac) == seenBLEMACs.end()) {
      seenBLEMACs.insert(mac);
      totalBLESlain++;

      if (mobName.endsWith("[BOSS]")) {
        heroXP += 250; // Bonus XP for Sentinel!
        mob["xp"] = 250;
        mob["name"] = "Flock Sentinel";
        latestEncounter = "BOSS DETECTED: Flock Sentinel!";
      } else {
        heroXP += 15; // Standard Janitor Mob
        mob["xp"] = 15;
        mob["name"] = mobName;
        latestEncounter = "MOB: " + mobName;
      }
    } else {
      mob["name"] = "CORPSE";
      mob["xp"]   = 0;
    }
  }
  pBLEScan->clearResults();
} else {
  latestEncounter = "BLE STANDBY (AWAITING STEPS/TIME)";
}

// Catch serial command after BLE scan finishes
checkSerialForDump();
  // --- C. WRITE JSONL TO SD ---
  File logFile = SD.open("/dungeon_walks.jsonl", FILE_APPEND);
  if (logFile) {
    serializeJson(doc, logFile);
    logFile.println();
    logFile.close();
  }

  savePlayerState();
}

// ==========================================
// 9. FLOOR PROGRESSION ENGINE
// ==========================================
int getStepsRequiredForFloor(int targetFloor) {
  if (targetFloor <= 1) return 0;
  return 2000 * (targetFloor - 1); // 2,000 steps = 1 Mile
}

int getRequiredLevelForFloor(int targetFloor) {
  return targetFloor + 4; // Floor 2 requires Level 6
}

void checkFloorProgression() {
  int targetFloor = currentFloor + 1;
  int reqSteps    = getStepsRequiredForFloor(targetFloor);
  int reqLevel    = getRequiredLevelForFloor(targetFloor);

  if (totalSteps >= reqSteps && heroLevel >= reqLevel) {
    currentFloor = targetFloor;
    
    tft.fillScreen(TFT_BLACK);
    tft.drawRect(5, 5, 310, 230, TFT_YELLOW);
    tft.setCursor(20, 60);
    tft.setTextColor(TFT_YELLOW, TFT_BLACK);
    tft.setTextSize(2);
    tft.println("STAIRCASE UNLOCKED!");
    
    tft.setCursor(20, 110);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setTextSize(2);
    tft.printf("DESCENDING TO FLOOR %d", currentFloor);
    
    delay(2500);
    drawHUDFrame();
  }
}

// ==========================================
// 10. HOME WI-FI OFFLOAD ENGINE
// ==========================================
void offloadLogsToHomeServer() {
  tft.fillScreen(TFT_BLACK);
  tft.setCursor(10, 30);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.setTextSize(1);
  tft.println("CONNECTING TO HOME NETWORK...");

  WiFi.mode(WIFI_STA);
  WiFi.begin(HOME_SSID, HOME_PASS);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    attempts++;
  }

  if (WiFi.status() != WL_CONNECTED) {
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.setCursor(10, 50);
    tft.println("WIFI CONNECTION FAILED!");
    delay(2000);
    WiFi.disconnect();
    WiFi.mode(WIFI_STA);
    return;
  }

  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.setCursor(10, 50);
  tft.println("CONNECTED! OFFLOADING LOGS...");

  File logFile = SD.open("/dungeon_walks.jsonl", FILE_READ);
  if (!logFile) {
    tft.setCursor(10, 70);
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.println("NO UN-SYNCED LOGS FOUND.");
    delay(2000);
    WiFi.disconnect();
    WiFi.mode(WIFI_STA);
    return;
  }

  HTTPClient http;
  int linesSent = 0;

  while (logFile.available()) {
    String line = logFile.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    http.begin(SERVER_URL);
    http.addHeader("Content-Type", "application/json");

    int httpCode = http.POST(line);
    if (httpCode == 200) linesSent++;
    http.end();
  }

  logFile.close();

  tft.setCursor(10, 80);
  tft.printf("SYNC COMPLETE! Sent %d records.", linesSent);

  SD.rename("/dungeon_walks.jsonl", "/dungeon_walks_synced.jsonl");

  delay(3000);

  WiFi.disconnect();
  WiFi.mode(WIFI_STA);
}

// ==========================================
// 11. HUD DRAWING & GRAPHICS
// ==========================================
void drawHUDFrame() {
  tft.fillScreen(TFT_BLACK);
  tft.drawRect(0, 0, 320, 240, TFT_GREEN);
  tft.setCursor(8, 8);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.setTextSize(1);
  tft.print("DUNGEON COMPANION");

  tft.setCursor(180, 8);
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.print("MODE: PEDOMETER");

  tft.drawLine(0, 22, 320, 22, TFT_GREEN);
  tft.drawLine(0, 180, 320, 180, TFT_GREEN);
  
  tft.setCursor(8, 190);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.print("STANDALONE CYD DECK");
}

int getHeroLevel(unsigned long xp) {
  return 1 + (xp / 1000);
}

void updateHUD() {
  checkLevelUp();

  heroLevel = getHeroLevel(heroXP);

  // Floor & Hero Level
  tft.setCursor(8, 30);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.printf("FLOOR: %-2d  | LEVEL: %-3d | XP: %-6lu", currentFloor, heroLevel, heroXP);

  // Steps, APs, and Janitor Mobs
  tft.setCursor(8, 50);
  tft.printf("STEPS: %-5d | APs: %-4d | MOBS: %-4d", totalSteps, totalAPSlain, totalBLESlain);

  // Latest Encounter
  tft.setCursor(8, 80);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.print("[LATEST ENCOUNTER]");
  
  tft.setCursor(8, 100);
  if (latestEncounter.startsWith("CORPSE")) {
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  } else if (latestEncounter.startsWith("BOSS")) {
    tft.setTextColor(TFT_MAGENTA, TFT_BLACK);
  } else if (latestEncounter.startsWith("TRAP")) {
    tft.setTextColor(TFT_RED, TFT_BLACK);
  } else if (latestEncounter.startsWith("MOB")) {
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
  } else {
    tft.setTextColor(TFT_GREEN, TFT_BLACK);
  }
  tft.printf("%-35s", latestEncounter.c_str());
}