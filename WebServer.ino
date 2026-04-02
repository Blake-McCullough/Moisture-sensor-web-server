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
bool initialLoad = true;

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
void saveAllDevices() {
  prefs.begin("devices", false);
  prefs.clear();
  prefs.putInt("count", deviceCount);
  
  for (int i = 0; i < deviceCount; i++) {
    String key = "dev_" + String(i);
    String value = devices[i].id + "|" +
                   devices[i].lastReading.time + "|" + 
                   String(devices[i].lastReading.rawValue) + "|" +
                   String(devices[i].lastReading.percent) + "|" +
                   String(devices[i].lastReading.battery, 2) + "|" +
                   String(devices[i].lastReading.batteryPercent, 1);
    prefs.putString(key.c_str(), value);
  }
  prefs.end();
}

void loadDevicesFromPrefs() {
  prefs.begin("devices", true);
  deviceCount = prefs.getInt("count", 0);
  Serial.println("Found " + String(deviceCount) + " devices in preferences");
  
  for (int i = 0; i < deviceCount && i < 10; i++) {
    String key = "dev_" + String(i);
    String val = prefs.getString(key.c_str(), "");
    
    if (val != "") {
      int sep1 = val.indexOf('|');
      int sep2 = val.indexOf('|', sep1 + 1);
      int sep3 = val.indexOf('|', sep2 + 1);
      int sep4 = val.indexOf('|', sep3 + 1);
      int sep5 = val.indexOf('|', sep4 + 1);
      
      if (sep1 > 0 && sep2 > sep1 && sep3 > sep2 && sep4 > sep3) {
        devices[i].id = val.substring(0, sep1);
        devices[i].lastReading.time = val.substring(sep1 + 1, sep2);
        devices[i].lastReading.rawValue = val.substring(sep2 + 1, sep3).toInt();
        devices[i].lastReading.percent = val.substring(sep3 + 1, sep4).toInt();
        devices[i].lastReading.battery = val.substring(sep4 + 1, sep5).toFloat();
        devices[i].lastReading.batteryPercent = val.substring(sep5 + 1).toFloat();
        Serial.println("  Loaded device " + devices[i].id);
      }
    }
  }
  prefs.end();
}

void saveWiFiCredentials(String ssid, String pass) {
  prefs.begin("wifiCreds", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  Serial.println("Saved WiFi credentials: " + ssid);
}

void loadWiFiCredentials() {
  prefs.begin("wifiCreds", true);
  staSSID = prefs.getString("ssid", "");
  staPass = prefs.getString("pass", "");
  prefs.end();
  
  if (staSSID != "") {
    Serial.println("Loaded WiFi credentials: " + staSSID);
  } else {
    Serial.println("No WiFi credentials found");
  }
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
    Serial.println("  NEW DEVICE ADDED: " + id);
    saveAllDevices();
    
    if (systemReady && !initialLoad) {
      Serial.println("  Rebooting to add to HomeKit...");
      needReboot = true;
      rebootTime = millis() + 2000;
    }
    return &devices[deviceCount - 1];
  }
  return NULL;
}

// ===== WEB HANDLERS =====
void handleData() {
  if (!systemReady) {
    server.send(200, "text/plain", "System starting up");
    return;
  }
  
  if(!server.hasArg("id") || !server.hasArg("value") || !server.hasArg("battery")) {
    server.send(400, "text/plain", "Missing parameters");
    return;
  }

  String id = server.arg("id");
  int rawValue = server.arg("value").toInt();
  float batteryVolts = server.arg("battery").toFloat();
  float batteryPercent = getBatteryPercent(batteryVolts);
  int percent = mapMoistureToPercent(rawValue);

  Serial.println("Data: ID=" + id + " Raw=" + String(rawValue) + " Moisture=" + String(percent) + "% Batt=" + String(batteryVolts) + "V");

  Device* dev = getDevice(id);
  if (dev != NULL) {
    dev->lastReading = { getTimeString(), rawValue, percent, batteryVolts, batteryPercent };
    saveAllDevices();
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
                "body{font-family:Arial;background:#111;color:#eee;margin:20px;}"
                "h1{color:#4CAF50;}"
                ".card{background:#222;border-radius:10px;padding:15px;margin:10px 0;}"
                ".moisture-bar{background:#333;border-radius:5px;height:30px;overflow:hidden;margin:10px 0;}"
                ".moisture-fill{background:#4CAF50;height:100%;transition:width 0.3s;line-height:30px;color:#fff;text-align:center;}"
                ".good{color:#4CAF50;}.low{color:#ff6b6b;}"
                ".button{background:#4CAF50;color:#fff;padding:10px 15px;border:none;border-radius:5px;"
                "cursor:pointer;text-decoration:none;display:inline-block;margin:5px;}"
                "code{background:#333;padding:2px 5px;border-radius:3px;}"
                ".status-online{color:#4CAF50;}"
                ".status-offline{color:#ff6b6b;}"
                "</style>"
                "</head><body>";
  html += "<h1>Plant Monitor Dashboard</h1>";
  html += "<p>IP: " + ip + ":8080 | Devices: " + String(deviceCount) + "</p>";
  html += "<div><a href='/setup' class='button'>Configure WiFi</a>";
  html += "<a href='/api/devices' class='button'>JSON API</a>";
  html += "<a href='/status' class='button'>System Status</a></div>";
  
  // Show WiFi status
  if (WiFi.status() == WL_CONNECTED) {
    html += "<div class='card'><strong>WiFi:</strong> Connected to <span class='status-online'>" + WiFi.SSID() + "</span> (IP: " + WiFi.localIP().toString() + ")</div>";
  } else {
    html += "<div class='card'><strong>WiFi:</strong> <span class='status-offline'>Not Connected</span> - Using AP mode only</div>";
  }
  
  if (deviceCount == 0) {
    html += "<div class='card'><h3>No devices yet</h3>";
    html += "<p>Send data using:</p>";
    html += "<code>curl \"http://" + ip + ":8080/data?id=1&value=2000&battery=3.8\"</code>";
    html += "<p>Or use the test form:</p>";
    html += "<form action='/data' method='GET'>";
    html += "ID: <input name='id' value='1' size='10'> ";
    html += "Value: <input name='value' value='2000' size='10'> ";
    html += "Battery: <input name='battery' value='3.8' size='10'> ";
    html += "<input type='submit' value='Send Test Data'>";
    html += "</form></div>";
  }
  
  for (int i = 0; i < deviceCount; i++) {
    Device d = devices[i];
    String moistureColor = (d.lastReading.percent < 30) ? "#ff6b6b" : 
                           (d.lastReading.percent < 60) ? "#ffa500" : "#4CAF50";
    
    html += "<div class='card'>";
    html += "<h2>Plant " + d.id + "</h2>";
    html += "<div class='moisture-bar'><div class='moisture-fill' style='width:" + String(d.lastReading.percent) + 
            "%;background:" + moistureColor + ";'>" + String(d.lastReading.percent) + "%</div></div>";
    html += "<p>Battery: " + String(d.lastReading.battery, 2) + "V</p>";
    html += "<p>Last: " + d.lastReading.time + "</p>";
    html += "</div>";
  }
  
  html += "<hr><p>HomeKit Code: <strong>466-37-726</strong></p>";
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
                ".info{color:#888;font-size:12px;}"
                "</style>"
                "</head><body>";
  html += "<h1>WiFi Configuration</h1>";
  
  // Show current WiFi status
  if (staSSID != "") {
    html += "<p>Current WiFi: <strong>" + staSSID + "</strong></p>";
  }
  
  html += "<form action='/save' method='POST'>";
  html += "SSID: <input name='ssid' value='" + staSSID + "' required><br>";
  html += "Password: <input type='password' name='pass'><br>";
  html += "<button type='submit'>Save & Reboot</button>";
  html += "</form>";
  
  // Also show available networks
  html += "<h2>Available Networks</h2>";
  html += "<button onclick='scanNetworks()'>Scan WiFi</button>";
  html += "<div id='networks'></div>";
  html += "<script>";
  html += "function scanNetworks() {";
  html += "  fetch('/scan').then(response => response.json()).then(data => {";
  html += "    let html = '<ul>';";
  html += "    data.forEach(net => { html += '<li><a href=\"#\" onclick=\"document.getElementById(\\'ssid\\').value=\\'' + net + '\\';return false;\">' + net + '</a></li>'; });";
  html += "    html += '</ul>';";
  html += "    document.getElementById('networks').innerHTML = html;";
  html += "  });";
  html += "}";
  html += "</script>";
  
  html += "<p><a href='/' style='color:#4CAF50;'>Back to Dashboard</a></p>";
  html += "</body></html>";
  server.send(200, "text/html", html);
}

void handleScanWiFi() {
  int n = WiFi.scanComplete();
  if (n == -2) {
    WiFi.scanNetworks(true);
    server.send(200, "application/json", "[]");
    return;
  }
  
  if (n > 0) {
    String json = "[";
    for (int i = 0; i < n; ++i) {
      if (i > 0) json += ",";
      json += "\"" + WiFi.SSID(i) + "\"";
    }
    json += "]";
    WiFi.scanDelete();
    server.send(200, "application/json", json);
  } else {
    server.send(200, "application/json", "[]");
  }
}

void handleSaveWiFi() {
  if (server.hasArg("ssid")) {
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    
    saveWiFiCredentials(ssid, pass);
    
    String html = "<!DOCTYPE html><html><body style='background:#111;color:#eee;text-align:center;padding:50px;'>";
    html += "<h2>WiFi Credentials Saved!</h2>";
    html += "<p>SSID: " + ssid + "</p>";
    html += "<p>Rebooting in 3 seconds...</p>";
    html += "<script>setTimeout(function(){ window.location.href = '/'; }, 3000);</script>";
    html += "</body></html>";
    server.send(200, "text/html", html);
    
    Serial.println("WiFi credentials saved. Rebooting...");
    delay(3000);
    ESP.restart();
  } else {
    server.send(400, "text/plain", "Missing SSID");
  }
}

void handleStatus() {
  String json = "{";
  json += "\"status\":\"online\",";
  json += "\"devices\":" + String(deviceCount) + ",";
  json += "\"wifi_connected\":" + String(WiFi.status() == WL_CONNECTED ? "true" : "false") + ",";
  json += "\"wifi_ssid\":\"" + WiFi.SSID() + "\",";
  json += "\"local_ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"ap_ip\":\"" + WiFi.softAPIP().toString() + "\",";
  json += "\"uptime\":" + String(millis() / 1000);
  json += "}";
  server.send(200, "application/json", json);
}

void handleAllData() {
  String json = "{\"devices\":[";
  for (int i = 0; i < deviceCount; i++) {
    Device d = devices[i];
    if (i > 0) json += ",";
    json += "{\"id\":\"" + d.id + "\",\"percent\":" + String(d.lastReading.percent) + 
            ",\"battery\":" + String(d.lastReading.battery, 2) + "}";
  }
  json += "],\"count\":" + String(deviceCount) + "}";
  server.send(200, "application/json", json);
}

void handleNotFound() {
  server.send(404, "text/plain", "Not found. Available endpoints: /, /data, /api/devices, /status, /setup, /scan");
}

void setupWebServer() {
  server.on("/data", HTTP_GET, handleData);
  server.on("/data", HTTP_POST, handleData);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/setup", HTTP_GET, handleSetupPage);
  server.on("/save", HTTP_POST, handleSaveWiFi);
  server.on("/scan", HTTP_GET, handleScanWiFi);
  server.on("/api/devices", HTTP_GET, handleAllData);
  server.on("/status", HTTP_GET, handleStatus);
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
  
  loadDevicesFromPrefs();
  loadWiFiCredentials();
  
  // Start AP mode
  WiFi.softAP(apSSID, apPass);
  Serial.println("AP Mode: " + String(apSSID) + " IP: " + WiFi.softAPIP().toString());
  
  // Try to connect to WiFi if credentials exist
  if (staSSID != "") {
     // This just means we dont have to do setup twice.
      homeSpan.setWifiCredentials(staSSID.c_str(), staPass.c_str());
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(staSSID.c_str(), staPass.c_str());
    Serial.print("Connecting to WiFi: " + staSSID);
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 30) {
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
      Serial.println("\nWiFi connection failed - using AP mode only");
    }
  } else {
    Serial.println("No WiFi credentials - using AP mode only");
  }

    // Initialize HomeSpan as Bridge
  homeSpan.begin(Category::Bridges, "Plant Monitor Bridge");
  
  
  // Create HomeKit accessories for all devices
  Serial.println("\nCreating HomeKit accessories...");
  for (int i = 0; i < deviceCount; i++) {
    Device d = devices[i];
    PlantAccessory* accessory = new PlantAccessory(d.id, d.lastReading.percent, 
                                                   d.lastReading.battery, d.lastReading.batteryPercent);
    Serial.println("  Created accessory for device " + d.id);
  }
  

  setupWebServer();
  
  delay(1000);
  systemReady = true;
  initialLoad = false;
  
  Serial.println("\n========================================");
  Serial.println("SYSTEM READY!");
  Serial.println("Web Dashboard: http://" + WiFi.softAPIP().toString() + ":8080");
  if (wifiConnected) {
    Serial.println("Also available: http://" + WiFi.localIP().toString() + ":8080");
  }
  Serial.println("HomeKit Bridge Code: 466-37-726");
  Serial.println("To configure WiFi: http://" + WiFi.softAPIP().toString() + ":8080/setup");
  Serial.println("========================================\n");
}

// ===== LOOP =====
void loop() {
  if (needReboot && systemReady && millis() > rebootTime) {
    Serial.println("Rebooting to add new device to HomeKit...");
    delay(100);
    ESP.restart();
  }  
  
  server.handleClient();
  homeSpan.poll();
  delay(10);
}