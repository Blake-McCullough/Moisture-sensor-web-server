#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <time.h>
#include <HomeSpan.h>

// ===== WIFI & WEB SERVER =====
WebServer server(8080);
Preferences prefs;

const char* apSSID = "PlantNet";
const char* apPass = "12345678";

String staSSID;
String staPass;

// ===== NTP TIME - UTC ONLY =====
const char* ntpServer = "pool.ntp.org";
const long gmtOffset_sec = 0;
const int daylightOffset_sec = 0;

// ===== CALIBRATION FOR CAPACITIVE SENSOR =====
const int MOISTURE_WET = 1500;
const int MOISTURE_DRY = 3500;

// ===== DATA STRUCTURES =====
struct Reading {
  String time;
  int rawValue;
  int percent;
  float battery;
  float batteryPercent;
};

struct Device {
  String id;
  Reading lastReading;
};

// ===== GLOBALS =====
Device devices[10];
int deviceCount = 0;
bool wifiConnected = false;
bool needReboot = false;
unsigned long rebootTime = 0;
bool systemReady = false;

// Forward declaration
class PlantAccessory;
PlantAccessory* homekitDevices[10] = {NULL};

// ===== HOMEKIT ACCESSORY =====
class PlantAccessory : public SpanAccessory {
public:
  Service::HumiditySensor *moistureService;
  Characteristic::CurrentRelativeHumidity *humidityChar;
  Service::BatteryService *batteryService;
  Characteristic::BatteryLevel *batteryChar;
  Characteristic::StatusLowBattery *lowBatteryChar;
  String deviceId;

  PlantAccessory(String id, int humidityPercent, float volts, float batteryPct) : SpanAccessory() {
    deviceId = id;
    
    new Service::AccessoryInformation();
    new Characteristic::Name(id.c_str());
    new Characteristic::Identify();
    new Characteristic::Manufacturer("Plant Monitor");
    new Characteristic::Model("Soil Sensor");
    new Characteristic::FirmwareRevision("1.0.0");
    
    moistureService = new Service::HumiditySensor();
    humidityChar = new Characteristic::CurrentRelativeHumidity(humidityPercent);
    
    batteryService = new Service::BatteryService();
    batteryChar = new Characteristic::BatteryLevel(batteryPct);
    lowBatteryChar = new Characteristic::StatusLowBattery((volts < 3.3) ? 1 : 0);
  }

  void update(int humidityPercent, float volts, float batteryPct) {
    humidityChar->setVal(humidityPercent);
    batteryChar->setVal(batteryPct);
    lowBatteryChar->setVal((volts < 3.3) ? 1 : 0);
  }
};

// ===== UTILITY FUNCTIONS =====
int mapMoistureToPercent(int raw) {
  if(raw > MOISTURE_DRY) raw = MOISTURE_DRY;
  if(raw < MOISTURE_WET) raw = MOISTURE_WET;
  return map(raw, MOISTURE_DRY, MOISTURE_WET, 0, 100);
}

float getBatteryPercent(float volts) {
  if (volts >= 4.2) return 100.0;
  if (volts <= 3.0) return 0.0;
  return (volts - 3.0) / (4.2 - 3.0) * 100.0;
}

String getTimeString() {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo)) {
    char buffer[30];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S UTC", &timeinfo);
    return String(buffer);
  }
  return String(millis() / 1000) + "s since boot";
}

// ===== PERSISTENCE =====
void saveDeviceToPrefs(Device* dev) {
  prefs.begin("devices", false);
  // Use the actual device ID as the key
  String key = "dev_" + dev->id;
  String value = dev->lastReading.time + "|" + 
                 String(dev->lastReading.rawValue) + "|" +
                 String(dev->lastReading.percent) + "|" +
                 String(dev->lastReading.battery, 2) + "|" +
                 String(dev->lastReading.batteryPercent, 1);
  prefs.putString(key.c_str(), value);
  prefs.end();
  Serial.println("  Saved device " + dev->id);
}

void loadDevicesFromPrefs() {
  prefs.begin("devices", true);
  deviceCount = 0;
  
  // We need to try to load devices by storing a separate list of IDs
  // For now, we'll check a few known possible device IDs
  // Better approach: store a separate "device_list" key with all IDs
  
  // Check if we have a device list
  if (prefs.isKey("device_list")) {
    String deviceList = prefs.getString("device_list", "");
    if (deviceList != "") {
      // Parse comma-separated list of device IDs
      int start = 0;
      int end = deviceList.indexOf(',');
      while (end > 0) {
        String deviceId = deviceList.substring(start, end);
        if (deviceId.length() > 0) {
          String key = "dev_" + deviceId;
          String val = prefs.getString(key.c_str(), "");
          if (val != "") {
            int sep1 = val.indexOf('|');
            int sep2 = val.indexOf('|', sep1 + 1);
            int sep3 = val.indexOf('|', sep2 + 1);
            int sep4 = val.indexOf('|', sep3 + 1);
            
            if (sep1 > 0 && sep2 > sep1 && sep3 > sep2) {
              devices[deviceCount].id = deviceId;
              devices[deviceCount].lastReading.time = val.substring(0, sep1);
              devices[deviceCount].lastReading.rawValue = val.substring(sep1 + 1, sep2).toInt();
              devices[deviceCount].lastReading.percent = val.substring(sep2 + 1, sep3).toInt();
              devices[deviceCount].lastReading.battery = val.substring(sep3 + 1, sep4).toFloat();
              devices[deviceCount].lastReading.batteryPercent = val.substring(sep4 + 1).toFloat();
              deviceCount++;
              Serial.println("  Loaded device: " + deviceId);
            }
          }
        }
        start = end + 1;
        end = deviceList.indexOf(',', start);
        if (end == -1) {
          // Last item
          deviceId = deviceList.substring(start);
          if (deviceId.length() > 0) {
            String key = "dev_" + deviceId;
            String val = prefs.getString(key.c_str(), "");
            if (val != "") {
              int sep1 = val.indexOf('|');
              int sep2 = val.indexOf('|', sep1 + 1);
              int sep3 = val.indexOf('|', sep2 + 1);
              int sep4 = val.indexOf('|', sep3 + 1);
              
              if (sep1 > 0 && sep2 > sep1 && sep3 > sep2) {
                devices[deviceCount].id = deviceId;
                devices[deviceCount].lastReading.time = val.substring(0, sep1);
                devices[deviceCount].lastReading.rawValue = val.substring(sep1 + 1, sep2).toInt();
                devices[deviceCount].lastReading.percent = val.substring(sep2 + 1, sep3).toInt();
                devices[deviceCount].lastReading.battery = val.substring(sep3 + 1, sep4).toFloat();
                devices[deviceCount].lastReading.batteryPercent = val.substring(sep4 + 1).toFloat();
                deviceCount++;
                Serial.println("  Loaded device: " + deviceId);
              }
            }
          }
          break;
        }
      }
    }
  }
  
  prefs.end();
  Serial.println("Total loaded: " + String(deviceCount) + " devices");
}

void updateDeviceList() {
  // Save the list of all device IDs
  prefs.begin("devices", false);
  String deviceList = "";
  for (int i = 0; i < deviceCount; i++) {
    if (i > 0) deviceList += ",";
    deviceList += devices[i].id;
  }
  prefs.putString("device_list", deviceList);
  prefs.end();
}

// ===== DEVICE MANAGEMENT =====
int getDeviceIndexByStringId(String id) {
  for (int i = 0; i < deviceCount; i++) {
    if (devices[i].id == id) return i;
  }
  return -1;
}

Device* getDevice(String id) {
  int idx = getDeviceIndexByStringId(id);
  if (idx >= 0) return &devices[idx];

  if (deviceCount < 10) {
    devices[deviceCount].id = id;
    devices[deviceCount].lastReading = {"Never", 0, 0, 0.0, 0.0};
    deviceCount++;
    updateDeviceList();  // Update the device list
    Serial.println("  NEW DEVICE ADDED: " + id);
    
    if (systemReady) {
      Serial.println("  Rebooting to add to HomeKit...");
      needReboot = true;
      rebootTime = millis() + 2000;
    }
    return &devices[deviceCount - 1];
  }
  Serial.println("  Max devices reached!");
  return NULL;
}

PlantAccessory* getHomekitDevice(String id, int humidityPercent, float volts, float batteryPct) {
  int idx = getDeviceIndexByStringId(id);
  
  if(idx < 0) return NULL;
  if(homekitDevices[idx] != NULL) return homekitDevices[idx];
  
  homekitDevices[idx] = new PlantAccessory(id, humidityPercent, volts, batteryPct);
  Serial.println("  Created HomeKit accessory for device " + id);
  return homekitDevices[idx];
}

// ===== WEB HANDLERS =====
void handleData() {
  if (!systemReady) {
    server.send(200, "text/plain", "System starting up, please retry in a few seconds");
    return;
  }
  
  if(!server.hasArg("id") || !server.hasArg("value") || !server.hasArg("battery")) {
    server.send(400, "text/plain", "Missing parameters. Use: ?id=X&value=Y&battery=Z");
    return;
  }

  String id = server.arg("id");
  int rawValue = server.arg("value").toInt();
  float batteryVolts = server.arg("battery").toFloat();
  float batteryPercent = getBatteryPercent(batteryVolts);
  int percent = mapMoistureToPercent(rawValue);

  Serial.println("\nDATA RECEIVED:");
  Serial.println("  ID: " + id);
  Serial.println("  Raw: " + String(rawValue));
  Serial.println("  Moisture: " + String(percent) + "%");
  Serial.println("  Battery: " + String(batteryVolts) + "V (" + String(batteryPercent, 0) + "%)");

  Device* dev = getDevice(id);
  if (dev != NULL) {
    dev->lastReading = { getTimeString(), rawValue, percent, batteryVolts, batteryPercent };
    saveDeviceToPrefs(dev);
    
    if (!needReboot) {
      PlantAccessory* hk = getHomekitDevice(dev->id, percent, batteryVolts, batteryPercent);
      if(hk != NULL) {
        hk->update(percent, batteryVolts, batteryPercent);
        Serial.println("  Updated HomeKit");
      }
    }
  }

  server.send(200, "text/plain", "OK");
}

void handleRoot() {
  String ip = WiFi.localIP().toString();
  if(ip == "0.0.0.0") ip = WiFi.softAPIP().toString();
  
  String html = "<!DOCTYPE html><html><head>"
                "<meta http-equiv='refresh' content='30'>"
                "<meta name='viewport' content='width=device-width, initial-scale=1'>"
                "<style>"
                "body{font-family:Arial, sans-serif;background:#111;color:#eee;margin:20px;}"
                "h1{color:#4CAF50;}"
                ".card{background:#222;border-radius:10px;padding:15px;margin:10px 0;}"
                ".moisture-bar{background:#333;border-radius:5px;height:30px;overflow:hidden;margin:10px 0;}"
                ".moisture-fill{background:#4CAF50;height:100%;transition:width 0.3s;line-height:30px;color:#fff;text-align:center;}"
                ".good{color:#4CAF50;}"
                ".low{color:#ff6b6b;}"
                ".medium{color:#ffa500;}"
                ".button{background:#4CAF50;color:#fff;padding:10px 15px;border:none;border-radius:5px;"
                "cursor:pointer;text-decoration:none;display:inline-block;margin:5px;font-size:14px;}"
                "code{background:#333;padding:2px 5px;border-radius:3px;}"
                "</style>"
                "</head><body>";
  html += "<h1>Plant Monitor Dashboard</h1>";
  html += "<p>IP: " + ip + ":8080 | Devices: " + String(deviceCount) + "</p>";
  html += "<div>";
  html += "<a href='/setup' class='button'>Configure WiFi</a>";
  html += "<a href='/api/devices' class='button'>JSON API</a>";
  html += "</div>";
  
  if (!systemReady) {
    html += "<div class='card' style='background:#ffa500;color:#111;'>";
    html += "<strong>System starting up... Please wait a moment.</strong>";
    html += "</div>";
  }
  
  if (deviceCount == 0) {
    html += "<div class='card'>";
    html += "<h3>No devices registered yet</h3>";
    html += "<p>Send data using:</p>";
    html += "<code>curl \"http://" + ip + ":8080/data?id=1&value=2000&battery=3.8\"</code>";
    html += "</div>";
  }
  
  for (int i = 0; i < deviceCount; i++) {
    Device d = devices[i];
    String moistureColor = (d.lastReading.percent < 30) ? "#ff6b6b" : 
                           (d.lastReading.percent < 60) ? "#ffa500" : "#4CAF50";
    String battClass = (d.lastReading.battery < 3.3) ? "low" : 
                       (d.lastReading.battery < 3.6) ? "medium" : "good";
    
    String moistureStatus = (d.lastReading.percent < 30) ? "Needs Water" : 
                            (d.lastReading.percent < 60) ? "Moderate" : "Well Watered";
    
    html += "<div class='card'>";
    html += "<h2>Plant " + d.id + "</h2>";
    html += "<div class='moisture-bar'>";
    html += "<div class='moisture-fill' style='width:" + String(d.lastReading.percent) + 
            "%;background:" + moistureColor + ";'>" + String(d.lastReading.percent) + "%</div></div>";
    html += "<p>" + moistureStatus + "</p>";
    html += "<table width='100%' style='margin-top:10px'>";
    html += "<tr><td>Raw Value:</td><td><strong>" + String(d.lastReading.rawValue) + "</strong></td></tr>";
    html += "tr><td>Battery:</td><td class='" + battClass + "'><strong>" + 
            String(d.lastReading.battery, 2) + "V</strong> (" + String(d.lastReading.batteryPercent, 0) + "%)</td></tr>";
    html += "<tr><td>Last Update:</td><td>" + d.lastReading.time + "</td></tr>";
    html += "</table>";
    html += "</div>";
  }
  
  if (needReboot) {
    html += "<div class='card' style='background:#4CAF50;color:#111;'>";
    html += "<strong>New device detected! Rebooting to add to HomeKit...</strong>";
    html += "</div>";
  }
  
  html += "<hr><p><small>HomeKit Setup Code: <strong>466-37-726</strong></small></p>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleSetupPage() {
  String html = "<!DOCTYPE html><html><head>"
                "<meta name='viewport' content='width=device-width, initial-scale=1'>"
                "<style>"
                "body{background:#111;color:#eee;font-family:Arial;padding:20px;}"
                "input,button{padding:10px;margin:5px;border-radius:5px;}"
                "input{background:#333;color:#fff;border:1px solid #555;width:200px;}"
                "button{background:#4CAF50;color:#fff;border:none;cursor:pointer;}"
                "</style>"
                "</head><body>";
  html += "<h1>WiFi Configuration</h1>";
  html += "<form action='/save' method='POST'>";
  html += "SSID: <input name='ssid' required><br>";
  html += "Password: <input type='password' name='pass'><br>";
  html += "<button type='submit'>Save & Reboot</button>";
  html += "</form>";
  html += "<p><a href='/' style='color:#4CAF50;'>Back to Dashboard</a></p>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleSaveWiFi() {
  if (server.hasArg("ssid")) {
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");

    prefs.begin("wifiCreds", false);
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.end();

    String html = "<html><body style='background:#111;color:#eee;text-align:center;padding:50px;'>";
    html += "<h2>WiFi Credentials Saved!</h2>";
    html += "<p>SSID: " + ssid + "</p>";
    html += "<p>Rebooting in 3 seconds...</p>";
    html += "</body></html>";
    server.send(200, "text/html", html);
    
    Serial.println("\nWiFi credentials saved. Rebooting...");
    delay(3000);
    ESP.restart();
  } else {
    server.send(400, "text/plain", "Missing SSID");
  }
}

void handleAllData() {
  String json = "{\"devices\":[";
  for (int i = 0; i < deviceCount; i++) {
    Device d = devices[i];
    if (i > 0) json += ",";
    json += "{";
    json += "\"id\":\"" + d.id + "\",";
    json += "\"percent\":" + String(d.lastReading.percent) + ",";
    json += "\"battery_volts\":" + String(d.lastReading.battery, 2) + ",";
    json += "\"battery_percent\":" + String(d.lastReading.batteryPercent, 0) + ",";
    json += "\"raw_value\":" + String(d.lastReading.rawValue) + ",";
    json += "\"time\":\"" + d.lastReading.time + "\"";
    json += "}";
  }
  json += "],\"count\":" + String(deviceCount) + "}";
  server.send(200, "application/json", json);
}

void handleStatus() {
  String json = "{";
  json += "\"status\":\"online\",";
  json += "\"devices\":" + String(deviceCount) + ",";
  json += "\"free_heap\":" + String(ESP.getFreeHeap()) + ",";
  json += "\"uptime_seconds\":" + String(millis() / 1000) + ",";
  json += "\"wifi_ssid\":\"" + WiFi.SSID() + "\",";
  json += "\"wifi_rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"local_ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"system_ready\":" + String(systemReady ? "true" : "false");
  json += "}";
  server.send(200, "application/json", json);
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found. Available endpoints: /, /data, /api/devices, /api/status, /setup");
}

void setupWebServer() {
  server.on("/data", HTTP_GET, handleData);
  server.on("/data", HTTP_POST, handleData);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/setup", HTTP_GET, handleSetupPage);
  server.on("/save", HTTP_POST, handleSaveWiFi);
  server.on("/api/devices", HTTP_GET, handleAllData);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.onNotFound(handleNotFound);
  server.begin();
  Serial.println("Web server started on port 8080");
}

// ===== SETUP =====
void setup() {
  Serial.begin(115200);
  delay(1000);
  
  Serial.println("\n========================================");
  Serial.println("ESP32 Plant Monitor Starting...");
  Serial.println("========================================");
  
  // Load saved devices
  loadDevicesFromPrefs();
  
  // Load WiFi credentials
  prefs.begin("wifiCreds", true);
  staSSID = prefs.getString("ssid", "");
  staPass = prefs.getString("pass", "");
  prefs.end();
  
  // Start AP mode
  WiFi.softAP(apSSID, apPass);
  Serial.println("AP Mode: " + String(apSSID) + " IP: " + WiFi.softAPIP().toString());
  
  // Try to connect to WiFi
  if (staSSID != "") {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(staSSID.c_str(), staPass.c_str());
    Serial.print("Connecting to: " + staSSID);
    
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
      delay(500);
      Serial.print(".");
      attempts++;
    }
    
    if (WiFi.status() == WL_CONNECTED) {
      wifiConnected = true;
      Serial.println("\nWiFi Connected!");
      Serial.println("  IP: " + WiFi.localIP().toString());
      configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
    } else {
      Serial.println("\nCould not connect - using AP only mode");
    }
  }
  
  // Create HomeKit accessories for ALL existing devices
  Serial.println("\nCreating HomeKit accessories...");
  for (int i = 0; i < deviceCount; i++) {
    Device d = devices[i];
    homekitDevices[i] = new PlantAccessory(d.id, d.lastReading.percent, 
                                           d.lastReading.battery, d.lastReading.batteryPercent);
    Serial.println("  Created accessory for device " + d.id);
  }
  
  // Initialize HomeSpan
  homeSpan.begin(Category::Bridges, "Plant Monitor Bridge");
  
  // Start web server
  setupWebServer();
  
  // Mark system as ready
  delay(2000);
  systemReady = true;
  
  Serial.println("\nSYSTEM READY!");
  Serial.println("Web Dashboard: http://" + WiFi.softAPIP().toString() + ":8080");
  if (wifiConnected) {
    Serial.println("Also available: http://" + WiFi.localIP().toString() + ":8080");
  }
  Serial.println("HomeKit Code: 466-37-726");
  Serial.println("========================================\n");
}

// ===== LOOP =====
void loop() {
  if (needReboot && systemReady && millis() > rebootTime) {
    Serial.println("Rebooting to add new device to HomeKit...");
    delay(100);
    ESP.restart();
  }
  
  if (!wifiConnected && WiFi.status() == WL_CONNECTED) {
    wifiConnected = true;
    Serial.println("\nWiFi Connected! IP: " + WiFi.localIP().toString());
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer);
  }
  
  server.handleClient();
  homeSpan.poll();
  delay(10);
}