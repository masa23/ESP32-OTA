#include <Arduino.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <ArduinoOTA.h>
#include <ESP32Ping.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <HTTPClient.h>
#include <Update.h>
#include <time.h>
#include <esp_task_wdt.h>
#include <FS.h>
#include <SPIFFS.h>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "syslog_handler.h"

// Firmware version
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "1.0.0"
#endif

// HTTP Server
#define HTTP_PORT 80
#define MAX_REQUEST_BODY_SIZE (4 * 1024)  // 4KBのリクエストボディサイズ制限
AsyncWebServer server(HTTP_PORT);

// OTA
#ifndef OTA_HOSTNAME
#define OTA_HOSTNAME "ESP32-OTA"
#endif

#ifndef OTA_PORT
#define OTA_PORT 3232
#endif

#ifndef OTA_PASSWORD
#error "OTA_PASSWORD must be provided via build_flags, for example -DOTA_PASSWORD=\"your-password\""
#endif
static_assert(sizeof(OTA_PASSWORD) > 1, "OTA_PASSWORD must not be empty");

// WiFi Config reset Pin
const int PIN_WIFI_RESET = 18;

struct GlobalVars
{
  bool rebootFlag = false;
  std::atomic<bool> otaInProgress{false};  // OTA実行中のフラグ（アトミック）
  std::atomic<bool> otaUrlPending{false};  // OTA URL処理待ちフラグ（アトミック）
  String SSID = "";
  String PASSWORD = "";
  String OTA_URL = "";
  int wifiErrorCount = 0;
  String NTP_SERVER = "ntp.nict.jp";
  String HOSTNAME = "ESP32-OTA";
};

GlobalVars globalVars;
std::mutex otaStateMutex;

static fs::SPIFFSFS StorageFS;
static const char WEB_FS_LABEL[] = "spiffs";
static const char STORAGE_FS_LABEL[] = "storage";
static const char DISABLED_WEB_FS_LABEL[] = "__webfs_disabled__";
static const char WEB_FS_BASE[] = "/spiffs";
static const char STORAGE_FS_BASE[] = "/storage";
static fs::FS *DataFS = &StorageFS;
static bool webFSOTAEnabled = false;

fs::FS &dataFS()
{
  return *DataFS;
}

// WiFi設定の読み込み
JsonDocument loadWiFiConfig()
{
  File file = dataFS().open("/wifi.json", FILE_READ);
  if (!file)
  {
    Serial.println("Failed to open file for reading");
    return JsonDocument();
  }

  JsonDocument json;
  DeserializationError error = deserializeJson(json, file);
  if (error)
  {
    Serial.println("Failed to parse wifi.json");
    file.close();
    return JsonDocument();
  }
  file.close();

  return json;
}

// WiFi AP Mode
void wifiAPMode()
{
  Serial.println("Starting AP mode...");
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(IPAddress(192, 168, 0, 1), IPAddress(192, 168, 0, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP("ESP32-OTA", "");
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());
  syslogPrintf(LOG_INFO, "AP IP address: %s", WiFi.softAPIP().toString().c_str());
}

// WiFiの初期化
void initWiFi()
{
  // 設定ファイルの読み込み
  JsonDocument json = loadWiFiConfig();
  if (json.isNull())
  {
    wifiAPMode();
    return;
  }

  Serial.println("wifi.json loaded");
  globalVars.SSID = json["ssid"].as<String>();
  globalVars.PASSWORD = json["password"].as<String>();

  // ホスト名の設定（WiFi.begin()の前に設定する必要がある）
  if (json["hostname"] != "")
  {
    globalVars.HOSTNAME = json["hostname"].as<String>();
    WiFi.setHostname(globalVars.HOSTNAME.c_str());
  }

  String type = json["type"].as<String>();

  if (type == "static")
  {
    if (json["ipaddress"] != "" && json["gateway"] != "" && json["netmask"] != "")
    {
      IPAddress ipaddr, gateway, netmask;
      if (!ipaddr.fromString(json["ipaddress"].as<String>()) ||
          !gateway.fromString(json["gateway"].as<String>()) ||
          !netmask.fromString(json["netmask"].as<String>()))
      {
        Serial.println("Invalid static IP configuration");
        syslogLog("Invalid static IP configuration", LOG_ERR);
        wifiAPMode();
        return;
      }

      if (json["nameservers"].is<JsonArray>() && json["nameservers"].size() >= 2)
      {
        IPAddress dns1, dns2;
        if (!dns1.fromString(json["nameservers"][0].as<String>()) ||
            !dns2.fromString(json["nameservers"][1].as<String>()))
        {
          Serial.println("Invalid DNS server configuration");
          syslogLog("Invalid DNS server configuration", LOG_ERR);
          wifiAPMode();
          return;
        }
        if (!WiFi.config(ipaddr, gateway, netmask, dns1, dns2))
        {
          Serial.println("Failed to configure static IP");
          syslogLog("Failed to configure static IP", LOG_ERR);
          wifiAPMode();
          return;
        }
      }
      else
      {
        if (!WiFi.config(ipaddr, gateway, netmask))
        {
          Serial.println("Failed to configure static IP");
          syslogLog("Failed to configure static IP", LOG_ERR);
          wifiAPMode();
          return;
        }
      }
    }
    else
    {
      Serial.println("Missing static IP configuration fields");
      syslogLog("Missing static IP configuration fields", LOG_ERR);
      wifiAPMode();
      return;
    }
  }
  else if (type == "dhcp")
  {
    // DHCPの場合、特に何も設定しない（デフォルトでDHCPが使用される）
    WiFi.config(INADDR_NONE, INADDR_NONE, INADDR_NONE);
  }
  else
  {
    Serial.println("Invalid type field in wifi.json");
    syslogLog("Invalid type field in wifi.json", LOG_ERR);
    wifiAPMode();
    return;
  }

  WiFi.begin(globalVars.SSID, globalVars.PASSWORD);
  int count = 0;
  while (WiFi.status() != WL_CONNECTED)
  {
    Serial.print(".");
    count++;
    delay(100);
    if (count > 30)
    {
      Serial.println("Failed to connect to WiFi");
      syslogLog("Failed to connect to WiFi", LOG_ERR);
      wifiAPMode();
      return;
    }
  }
  IPAddress ipaddr, gateway;
  ipaddr = WiFi.localIP();
  gateway = WiFi.gatewayIP();

  Serial.print("IP Address: ");
  Serial.println(ipaddr);
  Serial.print("Gateway: ");
  Serial.println(gateway);

  // ホスト名はWiFi.begin()の前に設定済み
  if (globalVars.HOSTNAME == "")
  {
    globalVars.HOSTNAME = WiFi.getHostname();
  }
}

void resetWiFi()
{
  // WiFiの設定を削除
  dataFS().remove("/wifi.json");
  Serial.println("WiFi settings deleted");
}

String getStoredOtaUrl()
{
  std::lock_guard<std::mutex> lock(otaStateMutex);
  return globalVars.OTA_URL;
}

void setStoredOtaUrl(const String &url)
{
  std::lock_guard<std::mutex> lock(otaStateMutex);
  globalVars.OTA_URL = url;
}

bool scheduleHttpOTA(const String &url)
{
  std::lock_guard<std::mutex> lock(otaStateMutex);
  if (globalVars.otaInProgress.load() || globalVars.otaUrlPending.load())
  {
    return false;
  }

  globalVars.OTA_URL = url;
  globalVars.otaUrlPending.store(true);
  return true;
}

bool takeScheduledHttpOTA(String &url)
{
  std::lock_guard<std::mutex> lock(otaStateMutex);
  if (!globalVars.otaUrlPending.load() || globalVars.otaInProgress.load())
  {
    return false;
  }

  url = globalVars.OTA_URL;
  globalVars.otaUrlPending.store(false);
  globalVars.otaInProgress.store(true);
  return true;
}

bool isValidOtaPassword(JsonDocument &json)
{
  String password = json["password"].as<String>();
  String otaPassword = json["ota_password"].as<String>();
  return password == OTA_PASSWORD || otaPassword == OTA_PASSWORD;
}

// HTTP OTA機能
bool httpOTA(const String &url)
{
  globalVars.otaInProgress.store(true);
  syslogPrintf(LOG_INFO, "Starting HTTP OTA from %s", url.c_str());
  Serial.printf("Starting HTTP OTA from %s\n", url.c_str());

  HTTPClient http;
  bool updateStarted = false;
  bool success = false;

  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setConnectTimeout(10000);
  http.setTimeout(30000);

  do
  {
    if (!http.begin(url))
    {
      syslogLog("HTTP OTA failed: invalid URL", LOG_ERR);
      Serial.println("HTTP OTA failed: invalid URL");
      break;
    }

    int httpResponseCode = http.GET();
    if (httpResponseCode != HTTP_CODE_OK)
    {
      syslogPrintf(LOG_ERR, "HTTP GET failed: %d", httpResponseCode);
      Serial.printf("HTTP GET failed: %d\n", httpResponseCode);
      break;
    }

    int contentLength = http.getSize();
    if (contentLength <= 0)
    {
      syslogLog("HTTP OTA failed: missing content length", LOG_ERR);
      Serial.println("HTTP OTA failed: missing content length");
      break;
    }

    syslogPrintf(LOG_INFO, "Firmware size: %d bytes", contentLength);
    Serial.printf("Firmware size: %d bytes\n", contentLength);

    if (!Update.begin(contentLength))
    {
      syslogPrintf(LOG_ERR, "Not enough space to begin OTA: %d bytes required", contentLength);
      Serial.printf("Not enough space to begin OTA: %d bytes required\n", contentLength);
      break;
    }
    updateStarted = true;

    WiFiClient *client = http.getStreamPtr();
    const size_t bufferSize = 1024;
    uint8_t buffer[bufferSize];
    size_t totalWritten = 0;
    int lastProgress = -1;

    while (http.connected() && totalWritten < (size_t)contentLength)
    {
      size_t available = client->available();
      if (available > 0)
      {
        size_t toRead = min(available, bufferSize);
        int bytesRead = client->readBytes(buffer, toRead);

        if (bytesRead <= 0)
        {
          delay(1);
          continue;
        }

        size_t written = Update.write(buffer, bytesRead);
        if (written != (size_t)bytesRead)
        {
          syslogPrintf(LOG_ERR, "Write error: %u != %d", (unsigned int)written, bytesRead);
          Serial.printf("Write error: %u != %d\n", (unsigned int)written, bytesRead);
          break;
        }

        totalWritten += written;

        int progress = (totalWritten * 100) / contentLength;
        if (progress != lastProgress && progress % 10 == 0)
        {
          syslogPrintf(LOG_INFO, "OTA Progress: %d%%", progress);
          Serial.printf("OTA Progress: %d%%\n", progress);
          lastProgress = progress;
        }
      }

      ArduinoOTA.handle();
      esp_task_wdt_reset();
      delay(1);
    }

    if (totalWritten != (size_t)contentLength)
    {
      syslogPrintf(LOG_ERR, "OTA download failed: %u/%d bytes written", (unsigned int)totalWritten, contentLength);
      Serial.printf("OTA download failed: %u/%d bytes written\n", (unsigned int)totalWritten, contentLength);
      break;
    }

    syslogPrintf(LOG_INFO, "OTA download complete: %u bytes", (unsigned int)totalWritten);
    Serial.printf("OTA download complete: %u bytes\n", (unsigned int)totalWritten);

    if (!Update.end())
    {
      syslogPrintf(LOG_ERR, "OTA update failed: %s", Update.errorString());
      Serial.printf("OTA update failed: %s\n", Update.errorString());
      break;
    }

    success = true;
    syslogLog("OTA update finished successfully", LOG_INFO);
    Serial.println("OTA update finished successfully");
    globalVars.rebootFlag = true;
  } while (false);

  if (!success && updateStarted)
  {
    Update.abort();
  }

  http.end();
  globalVars.otaInProgress.store(false);
  return success;
}

void onNotFound(AsyncWebServerRequest *request)
{
  if (request->url().startsWith("/api/"))
  {
    request->send(404);
    return;
  }

  request->send(SPIFFS, "/web/index.html", "text/html");
}

void sendErrorResponse(AsyncWebServerRequest *request, int code, const char *message)
{
  JsonDocument json;
  json["status"] = "error";
  json["message"] = message;
  request->send(code, "application/json", json.as<String>());
}

void clearRequestBody(AsyncWebServerRequest *request)
{
  free(request->_tempObject);
  request->_tempObject = nullptr;
}

bool collectRequestBody(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total, String &body)
{
  if (total > MAX_REQUEST_BODY_SIZE)
  {
    clearRequestBody(request);
    sendErrorResponse(request, 413, "Request body too large");
    return false;
  }

  if (index == 0)
  {
    clearRequestBody(request);
    request->_tempObject = malloc(total + 1);
    if (request->_tempObject == nullptr)
    {
      sendErrorResponse(request, 500, "Failed to allocate request body");
      return false;
    }
  }

  char *buffer = static_cast<char *>(request->_tempObject);
  if (buffer == nullptr)
  {
    sendErrorResponse(request, 400, "Invalid request body");
    return false;
  }

  if (index + len > total)
  {
    clearRequestBody(request);
    sendErrorResponse(request, 400, "Invalid request body");
    return false;
  }

  memcpy(buffer + index, data, len);
  if (index + len != total)
  {
    return false;
  }

  buffer[total] = '\0';
  body = String(buffer);
  clearRequestBody(request);
  return true;
}

void postWiFi(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
{
  String requestBody;
  if (!collectRequestBody(request, data, len, index, total, requestBody))
  {
    return;
  }

  JsonDocument json;
  DeserializationError error = deserializeJson(json, requestBody);
  // エラー処理
  if (error)
  {
    sendErrorResponse(request, 400, "Invalid JSON");
    return;
  }

  Serial.println("WiFi config received");

  if (json["ssid"] == "")
  {
    sendErrorResponse(request, 400, "SSID is null");
    return;
  }
  else if (json["password"] == "")
  {
    sendErrorResponse(request, 400, "Password is null");
    return;
  }

  String type = json["type"].as<String>();

  if (type == "static")
  {
    if (json["ipaddress"] != "" && json["netmask"] != "" && json["gateway"] != "")
    {
      // IPアドレスの設定
      IPAddress netmask;
      if (!netmask.fromString(json["netmask"].as<String>()))
      {
        sendErrorResponse(request, 400, "Invalid netmask");
        return;
      }
      IPAddress ipaddress;
      if (!ipaddress.fromString(json["ipaddress"].as<String>()))
      {
        sendErrorResponse(request, 400, "Invalid ipaddress");
        return;
      }
      IPAddress gateway;
      if (!gateway.fromString(json["gateway"].as<String>()))
      {
        sendErrorResponse(request, 400, "Invalid gateway");
        return;
      }

      if (json["nameservers"].is<JsonArray>() && json["nameservers"].size() >= 2)
      {
        IPAddress dns1, dns2;
        if (!dns1.fromString(json["nameservers"][0].as<String>()) ||
            !dns2.fromString(json["nameservers"][1].as<String>()))
        {
          sendErrorResponse(request, 400, "Invalid DNS server");
          return;
        }
        if (!WiFi.config(ipaddress, gateway, netmask, dns1, dns2))
        {
          sendErrorResponse(request, 500, "Failed to set IP address");
          return;
        }
      }
      else
      {
        if (!WiFi.config(ipaddress, gateway, netmask))
        {
          sendErrorResponse(request, 500, "Failed to set IP address");
          return;
        }
      }
    }
    else
    {
      sendErrorResponse(request, 400, "Missing static IP configuration fields");
      return;
    }
  }
  else if (type == "dhcp")
  {
    // DHCPの場合、特に何も設定しない（デフォルトでDHCPが使用される）
  }
  else
  {
    sendErrorResponse(request, 400, "Invalid type field");
    return;
  }

  // WiFiのSSIDとパスワードを保存
  File file = dataFS().open("/wifi.json", FILE_WRITE);
  if (!file)
  {
    sendErrorResponse(request, 500, "Failed to open file for writing");
    return;
  }
  serializeJson(json, file);
  file.close();

  json.clear();
  json["status"] = "ok";
  json["message"] = "WiFi connected";
  json["ip"] = WiFi.localIP().toString();
  request->send(200, "application/json", json.as<String>());
  globalVars.rebootFlag = true;
}

JsonDocument jsonReadFile(String fileName)
{
  File file = dataFS().open(fileName, FILE_READ);
  if (!file)
  {
    Serial.println("Failed to open file for reading");
    return JsonDocument();
  }
  JsonDocument json;
  DeserializationError error = deserializeJson(json, file);
  if (error)
  {
    Serial.println("Failed to parse JSON file: " + fileName);
    file.close();
    return JsonDocument();
  }
  file.close();
  return json;
}

void getConfig(AsyncWebServerRequest *request)
{
  JsonDocument json;

  // Load wifi.json
  JsonDocument wifi = jsonReadFile("/wifi.json");
  if (wifi.isNull())
  {
    wifi["ssid"] = "";
    wifi["password"] = "";
    wifi["hostname"] = globalVars.HOSTNAME;
    wifi["type"] = "dhcp";
    wifi["ipaddress"] = "";
    wifi["gateway"] = "";
    wifi["netmask"] = "";
    wifi["nameservers"].to<JsonArray>();
  }
  json["wifi"] = wifi;

  // Get hostname from wifi.json or use default
  String hostname = wifi["hostname"].as<String>();
  if (hostname == "")
  {
    hostname = "ESP32-OTA";
  }
  json["hostname"] = hostname;

  // OTA URLを返す
  json["ota_url"] = getStoredOtaUrl();

  // Load syslog.json
  JsonDocument syslog = jsonReadFile("/syslog.json");
  if (!syslog.isNull())
  {
    json["syslog"] = syslog;
  }

  // Return NTP server setting
  json["ntp_server"] = globalVars.NTP_SERVER;

  json["status"] = "ok";
  request->send(200, "application/json", json.as<String>());
}

void triggerOTAUpdate(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
{
  String requestBody;
  if (!collectRequestBody(request, data, len, index, total, requestBody))
  {
    return;
  }

  if (globalVars.otaInProgress.load() || globalVars.otaUrlPending.load())
  {
    sendErrorResponse(request, 409, "OTA already in progress");
    return;
  }

  JsonDocument json;
  DeserializationError error = deserializeJson(json, requestBody);
  if (error)
  {
    sendErrorResponse(request, 400, "Invalid JSON");
    return;
  }

  if (!isValidOtaPassword(json))
  {
    sendErrorResponse(request, 401, "Invalid OTA password");
    return;
  }

  // OTA URLを取得
  String otaUrl = json["ota_url"].as<String>();
  if (otaUrl.length() == 0)
  {
    sendErrorResponse(request, 400, "OTA URL is not set");
    return;
  }

  if (!otaUrl.startsWith("http://") && !otaUrl.startsWith("https://"))
  {
    sendErrorResponse(request, 400, "OTA URL must start with http:// or https://");
    return;
  }

  if (!scheduleHttpOTA(otaUrl))
  {
    sendErrorResponse(request, 409, "OTA already in progress");
    return;
  }

  json.clear();
  json["status"] = "ok";
  json["message"] = "OTA update scheduled";
  request->send(202, "application/json", json.as<String>());
}

// Handler for POST /api/syslog
void postSyslog(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
{
  String requestBody;
  if (!collectRequestBody(request, data, len, index, total, requestBody))
  {
    return;
  }

  JsonDocument json;
  DeserializationError error = deserializeJson(json, requestBody);
  if (error)
  {
    sendErrorResponse(request, 400, "Invalid JSON");
    return;
  }

  // Update hostname if provided
  if (!json["hostname"].isNull())
  {
    String newHostname = json["hostname"].as<String>();
    if (newHostname.length() > 0)
    {
      globalVars.HOSTNAME = newHostname;
      WiFi.setHostname(globalVars.HOSTNAME.c_str());
      
      // Update wifi.json to persist the new hostname
      JsonDocument wifiJson = loadWiFiConfig();
      if (!wifiJson.isNull())
      {
        wifiJson["hostname"] = globalVars.HOSTNAME;
        File wifiFile = dataFS().open("/wifi.json", FILE_WRITE);
        if (wifiFile)
        {
          serializeJson(wifiJson, wifiFile);
          wifiFile.close();
        }
      }
    }
  }

  // Save Syslog settings
  File file = dataFS().open("/syslog.json", FILE_WRITE);
  if (!file)
  {
    sendErrorResponse(request, 500, "Failed to open file for writing");
    return;
  }
  serializeJson(json, file);
  file.close();

  // Reinitialize Syslog with new settings (no reboot required)
  reinitSyslog(globalVars.HOSTNAME);

  json.clear();
  json["status"] = "ok";
  json["message"] = "Syslog config updated and applied";
  request->send(200, "application/json", json.as<String>());
  // Note: No reboot required for Syslog changes
}

// Handler for POST /api/ntp
void postNtp(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
{
  String requestBody;
  if (!collectRequestBody(request, data, len, index, total, requestBody))
  {
    return;
  }

  JsonDocument json;
  DeserializationError error = deserializeJson(json, requestBody);
  if (error)
  {
    sendErrorResponse(request, 400, "Invalid JSON");
    return;
  }

  String ntpServer = json["ntp_server"].as<String>();
  if (ntpServer.length() == 0)
  {
    sendErrorResponse(request, 400, "NTP server is not set");
    return;
  }

  // 保存用JSONドキュメント作成
  JsonDocument ntpJson;
  ntpJson["ntp_server"] = ntpServer;

  // 保存
  File file = dataFS().open("/ntp.json", FILE_WRITE);
  if (!file)
  {
    sendErrorResponse(request, 500, "Failed to open file for writing");
    return;
  }
  serializeJson(ntpJson, file);
  file.close();

  // メモリ内の変数も更新
  globalVars.NTP_SERVER = ntpServer;

  // NTP設定を動的に適用（再起動なし）
  configTime(9 * 3600L, 0, globalVars.NTP_SERVER.c_str());

  JsonDocument responseJson;
  responseJson["status"] = "ok";
  responseJson["message"] = "NTP config updated and applied";
  request->send(200, "application/json", responseJson.as<String>());
}

void getStatus(AsyncWebServerRequest *request)
{
  JsonDocument json;

  // Get hostname
  String hostname = ArduinoOTA.getHostname();
  json["hostname"] = hostname;

  // Firmware version and build info
  json["firmware_version"] = FIRMWARE_VERSION;
  
  // Build date in ISO 8601 format
  const char months[][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  char dateStr[20];
  int year, month, day, hour, minute, second;
  sscanf(__DATE__, "%s %d %d", dateStr, &day, &year);
  for (month = 0; month < 12; month++) {
    if (strcmp(dateStr, months[month]) == 0) break;
  }
  month++;
  sscanf(__TIME__, "%d:%d:%d", &hour, &minute, &second);
  sprintf(dateStr, "%04d-%02d-%02dT%02d:%02d:%02d", year, month, day, hour, minute, second);
  json["build_date"] = dateStr;

  // Get IP address
  IPAddress ip = WiFi.localIP();
  json["ip_address"] = ip.toString();

  // Get subnet mask
  IPAddress subnet = WiFi.subnetMask();
  json["subnet_mask"] = subnet.toString();

  // Get gateway IP
  IPAddress gateway = WiFi.gatewayIP();
  json["gateway"] = gateway.toString();

  // Get DNS server IP
  IPAddress dns = WiFi.dnsIP();
  json["dns_server"] = dns.toString();

  json["wifi_connected"] = WiFi.status() == WL_CONNECTED;
  json["ap_mode"] = WiFi.getMode() == WIFI_AP;
  json["ota_in_progress"] = globalVars.otaInProgress.load();
  json["ota_pending"] = globalVars.otaUrlPending.load();
  json["free_heap"] = ESP.getFreeHeap();
  json["sketch_size"] = ESP.getSketchSize();
  json["free_sketch_space"] = ESP.getFreeSketchSpace();
  json["uptime_ms"] = millis();

  // Get system time (ESP32 internal time from NTP)
  time_t now = time(nullptr);
  struct tm *timeinfo = localtime(&now);
  char timeStr[64];
  strftime(timeStr, sizeof(timeStr), "%Y-%m-%dT%H:%M:%S%z", timeinfo);
  json["system_time"] = timeStr;

  json["status"] = "ok";
  request->send(200, "application/json", json.as<String>());
}

void postConfig(AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
{
  String requestBody;
  if (!collectRequestBody(request, data, len, index, total, requestBody))
  {
    return;
  }

  JsonDocument json;
  Serial.println("Config update request received");
  DeserializationError error = deserializeJson(json, requestBody);
  // エラー処理
  if (error)
  {
    sendErrorResponse(request, 400, "Invalid JSON");
    return;
  }

  // WiFi 設定を保存
  if (!json["wifi"].isNull())
  {
    File wifiFile = dataFS().open("/wifi.json", FILE_WRITE);
    if (!wifiFile)
    {
      sendErrorResponse(request, 500, "Failed to open wifi.json for writing");
      return;
    }
    serializeJson(json["wifi"], wifiFile);
    wifiFile.close();
  }

  // OTA URLを保存
  if (!json["ota_url"].isNull())
  {
    setStoredOtaUrl(json["ota_url"].as<String>());
  }

  // Syslog 設定を保存
  if (!json["syslog"].isNull())
  {
    File syslogFile = dataFS().open("/syslog.json", FILE_WRITE);
    if (!syslogFile)
    {
      sendErrorResponse(request, 500, "Failed to open syslog.json for writing");
      return;
    }
    serializeJson(json["syslog"], syslogFile);
    syslogFile.close();
  }

  if (!json["ntp_server"].isNull())
  {
    JsonDocument ntpJson;
    ntpJson["ntp_server"] = json["ntp_server"].as<String>();
    File ntpFile = dataFS().open("/ntp.json", FILE_WRITE);
    if (!ntpFile)
    {
      sendErrorResponse(request, 500, "Failed to open ntp.json for writing");
      return;
    }
    serializeJson(ntpJson, ntpFile);
    ntpFile.close();
  }

  json.clear();
  json["status"] = "ok";
  json["message"] = "Config updated";
  request->send(200, "application/json", json.as<String>());
  globalVars.rebootFlag = true;
}

bool prefixMatch(const char *str, const char *prefix)
{
  size_t prefixLen = strlen(prefix);
  size_t strLen = strlen(str);
  if (strLen < prefixLen)
    return false;
  return strncmp(str, prefix, prefixLen) == 0;
}

bool suffixMatch(const char *str, const char *suffix)
{
  size_t suffixLen = strlen(suffix);
  size_t strLen = strlen(str);
  if (strLen < suffixLen)
    return false;
  return strcmp(str + strLen - suffixLen, suffix) == 0;
}

void initOTA()
{
  if (WiFi.status() != WL_CONNECTED && WiFi.getMode() != WIFI_AP)
  {
    Serial.println("OTA skipped: WiFi is not ready");
    syslogLog("OTA skipped: WiFi is not ready", LOG_WARNING);
    return;
  }

  String hostname = globalVars.HOSTNAME;
  if (hostname == "")
  {
    hostname = OTA_HOSTNAME;
  }

  ArduinoOTA.setHostname(hostname.c_str());
  ArduinoOTA.setPort(OTA_PORT);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setPartitionLabel(webFSOTAEnabled ? WEB_FS_LABEL : DISABLED_WEB_FS_LABEL);
  ArduinoOTA.onStart([]()
                     {
                       String type = "firmware";
                       if (ArduinoOTA.getCommand() == U_SPIFFS)
                       {
                         type = "filesystem";
                         SPIFFS.end();
                       }
                       Serial.println("Start OTA update: " + type);
                       syslogPrintf(LOG_INFO, "Start OTA update: %s", type.c_str()); });
  ArduinoOTA.onEnd([]()
                   {Serial.println("\nEnd OTA");
                    syslogLog("End OTA", LOG_INFO); });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total)
                        {
                          if (total > 0)
                          {
                            unsigned int percent = (progress * 100) / total;
                            Serial.printf("Progress: %u%%\r", percent);
                            syslogPrintf(LOG_INFO, "OTA Progress: %u%%", percent);
                          } });
  ArduinoOTA.onError([](ota_error_t error)
                     {
    Serial.printf("Error[%u]: ", error);
    syslogPrintf(LOG_ERR, "OTA Error[%u]", error);
    if (error == OTA_AUTH_ERROR) {
      Serial.println("Auth Failed");
      syslogLog("OTA Auth Failed", LOG_ERR);
    } else if (error == OTA_BEGIN_ERROR) {
      Serial.println("Begin Failed");
      syslogLog("OTA Begin Failed", LOG_ERR);
    } else if (error == OTA_CONNECT_ERROR) {
      Serial.println("Connect Failed");
      syslogLog("OTA Connect Failed", LOG_ERR);
    } else if (error == OTA_RECEIVE_ERROR) {
      Serial.println("Receive Failed");
      syslogLog("OTA Receive Failed", LOG_ERR);
    } else if (error == OTA_END_ERROR) {
      Serial.println("End Failed");
      syslogLog("OTA End Failed", LOG_ERR);
    } });
  ArduinoOTA.begin();

  Serial.printf("OTA ready: %s port %d\n", hostname.c_str(), OTA_PORT);
}

void webServer()
{
  // Web Server
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "*");
  server.on("/api/wifi", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, postWiFi);
  server.on("/api/config", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, postConfig);
  server.on("/api/syslog", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, postSyslog);
  server.on("/api/ntp", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, postNtp);
  server.on("/api/config", HTTP_GET, getConfig);
  server.on("/api/status", HTTP_GET, getStatus);
  server.on("/api/ota-update", HTTP_POST, [](AsyncWebServerRequest *request) {}, NULL, triggerOTAUpdate);
  server.serveStatic("/", SPIFFS, "/web/").setDefaultFile("index.html").setTryGzipFirst(true);
  server.onNotFound(onNotFound);
  server.begin();
}

void setup()
{
  // WiFi DeleteのPINを設定 (プルアップ抵抗を使用)
  pinMode(PIN_WIFI_RESET, INPUT_PULLUP);

  Serial.begin(115200);
  bool storageMounted = StorageFS.begin(true, STORAGE_FS_BASE, 10, STORAGE_FS_LABEL);
  if (!SPIFFS.begin(true, WEB_FS_BASE, 10, WEB_FS_LABEL))
  {
    Serial.println("SPIFFS Mount Failed");
    return;
  }
  if (!storageMounted)
  {
    Serial.println("StorageFS unavailable, using Web SPIFFS for data and disabling filesystem OTA");
    DataFS = &SPIFFS;
  }
  else
  {
    webFSOTAEnabled = true;
  }
  setSyslogConfigFS(dataFS());

  // WiFiの初期化
  initWiFi();

  // Syslogの初期化
  initSyslog(globalVars.HOSTNAME);

  // NTPサーバ設定を読み込み
  JsonDocument ntp = jsonReadFile("/ntp.json");
  if (!ntp.isNull())
  {
    globalVars.NTP_SERVER = ntp["ntp_server"].as<String>();
  }

  // Web Serverの初期化
  webServer();

  // OTAの初期化
  initOTA();

  // タイムゾーンの設定
  configTime(9 * 3600L, 0, globalVars.NTP_SERVER.c_str());

  syslogPrintf(LOG_INFO, "started with IP: %s", WiFi.localIP().toString().c_str());
}

void loop()
{
  // OTAの処理
  if (WiFi.status() == WL_CONNECTED || WiFi.getMode() == WIFI_AP)
  {
    ArduinoOTA.handle();
  }

  String scheduledOtaUrl;
  if (takeScheduledHttpOTA(scheduledOtaUrl))
  {
    httpOTA(scheduledOtaUrl);
  }

  // WiFiのリセット
  // リセットボタンが押された場合（LOWでアクティブ）、WiFiの設定を削除して再起動
  if (digitalRead(PIN_WIFI_RESET) == LOW)
  {
    Serial.println("WiFi reset");
    syslogLog("WiFi reset", LOG_WARNING);
    resetWiFi();
    ESP.restart();
  }

  // WiFiの状態監視
  if (WiFi.status() != WL_CONNECTED && WiFi.getMode() != WIFI_AP)
  {
    globalVars.wifiErrorCount++;
    if (globalVars.wifiErrorCount > 50)
    {
      Serial.println("WiFi error");
      globalVars.wifiErrorCount = 0;
      ESP.restart();
    }
  }
  if (WiFi.status() == WL_CONNECTED && WiFi.getMode() != WIFI_AP)
  {
    // gatewayにpingを送信
    if (!Ping.ping(WiFi.gatewayIP(), 5))
    {
      Serial.println("Ping failed");
      globalVars.wifiErrorCount++;
      if (globalVars.wifiErrorCount > 5)
      {
        Serial.println("WiFi error");
        globalVars.wifiErrorCount = 0;
        ESP.restart();
      }
    }
    else
    {
      globalVars.wifiErrorCount = 0;
    }
  }
  if (globalVars.rebootFlag)
  {
    delay(1000);
    Serial.println("Rebooting...");
    ESP.restart();
  }

  delay(100);
}
