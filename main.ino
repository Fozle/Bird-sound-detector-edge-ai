/*
  BirdMonitor - Seeed Studio XIAO ESP32-S3 + ICS43434
  Wi-Fi provisioning version

  Wi-Fi setup:
    - No saved Wi-Fi, or Wi-Fi keeps failing -> setup mode starts
    - Setup hotspot: BirdMonitor-XXXXXX   password: SETUP_AP_PASSWORD
    - Open http://192.168.4.1 on the phone, pick the home Wi-Fi, enter password
    - Board saves the details (NVS flash), restarts, and connects
    - Hold the BOOT button for 3 seconds (after boot) to forget saved Wi-Fi

  Wiring (ICS43434 -> XIAO ESP32-S3):
    3V   -> 3V3
    GND  -> GND
    SEL  -> GND    (left channel)
    BCLK -> D8  (GPIO 7)
    LRCL -> D9  (GPIO 8)
    DOUT -> D10 (GPIO 9)

  Arduino settings:
    Board: XIAO_ESP32S3, Arduino ESP32 core 2.0.18
    Tools -> USB CDC On Boot: Enabled
    Library: ArduinoJson
*/

#include <WiFi.h>
#include <WiFiClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <driver/i2s.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <string.h>

// ============ CONFIGURATION ============
#define SERVER_HOST     "92.5.108.238"
#define SERVER_PORT     8000
#define SERVER_PATH     "/upload"

// Setup hotspot. Must be at least 8 characters. Change it before giving devices away.
#define SETUP_AP_PASSWORD     "birdsetup"
#define SETUP_TIMEOUT_MS      600000UL   // 10 minutes, then restart and retry
#define MAX_WIFI_FAILURES_BEFORE_SETUP  3

#define BOOT_BUTTON_PIN   0      // XIAO BOOT button (GPIO 0); verify on your board
#define FORGET_HOLD_MS    3000

// XIAO ESP32-S3 pins for ICS43434
#define I2S_BCLK_PIN    7    // D8
#define I2S_WS_PIN      8    // D9 (LRCL)
#define I2S_DOUT_PIN    9    // D10 (DOUT)
#define I2S_PORT        I2S_NUM_0

// Audio format
#define SAMPLE_RATE       16000
#define RECORD_SECONDS    5
#define BITS_PER_SAMPLE   16
#define NUM_CHANNELS      1

#define WAV_HEADER_SIZE   44
#define PCM_DATA_SIZE     (SAMPLE_RATE * RECORD_SECONDS * NUM_CHANNELS * (BITS_PER_SAMPLE / 8))
#define WAV_FILE_SIZE     (WAV_HEADER_SIZE + PCM_DATA_SIZE)

// Gain (same as the tested build; see notes about clipping)
#define I2S_SHIFT         11
#define GAIN_FACTOR       2.0f
#define I2S_READ_CHUNK_SAMPLES  512

#define WIFI_TIMEOUT_MS           20000
#define HTTP_CONNECT_TIMEOUT_MS   10000
#define HTTP_RESPONSE_TIMEOUT_MS  120000

// ============ GLOBALS ============
uint8_t *wavBuffer = nullptr;
String deviceId;          // e.g. "BM-A1B2C3", from the Wi-Fi MAC address
String savedSsid;
String savedPass;
String networkOptions;    // <option> list for the setup page
int wifiFailures = 0;
WebServer webServer(80);

// ============ FORWARD DECLARATIONS ============
void makeDeviceId();
bool loadCredentials();
void saveCredentials(const String &ssid, const String &pass);
void clearCredentials();
bool connectWiFi();
bool ensureWiFiConnected();
void runSetupPortal();
String buildNetworkOptions();
String htmlEscape(const String &text);
void handleRoot();
void handleSave();
void handleRedirect();
bool i2sInit();
void i2sDeinit();
bool recordAudio(uint8_t *pcmDestination, uint32_t pcmDataSize);
void writeWavHeader(uint8_t *buffer, uint32_t pcmDataSize);
bool uploadWavFile(uint8_t *fileBuffer, size_t fileSize);
bool printTopDetection(const String &jsonBody);

// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(1500);
  Serial.println();
  Serial.println("================================");
  Serial.println("BirdMonitor - XIAO ESP32-S3");
  Serial.println("================================");

  makeDeviceId();
  Serial.print("Device ID: ");
  Serial.println(deviceId);

  if (psramFound()) {
    wavBuffer = (uint8_t *)heap_caps_malloc(WAV_FILE_SIZE, MALLOC_CAP_SPIRAM);
  }
  if (!wavBuffer) {
    wavBuffer = (uint8_t *)malloc(WAV_FILE_SIZE);
  }
  if (!wavBuffer) {
    Serial.println("ERROR: WAV memory allocation failed. Halting.");
    while (true) {
      delay(1000);
    }
  }

  // Hold BOOT for 3 seconds to forget the saved Wi-Fi
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  if (digitalRead(BOOT_BUTTON_PIN) == LOW) {
    unsigned long pressStart = millis();
    while (digitalRead(BOOT_BUTTON_PIN) == LOW && millis() - pressStart < FORGET_HOLD_MS) {
      delay(50);
    }
    if (digitalRead(BOOT_BUTTON_PIN) == LOW) {
      clearCredentials();
      Serial.println("Saved Wi-Fi forgotten.");
    }
  }

  if (!loadCredentials()) {
    Serial.println("No saved Wi-Fi. Starting setup mode.");
    runSetupPortal();   // does not return
  }

  Serial.print("Saved Wi-Fi: ");
  Serial.println(savedSsid);

  if (!connectWiFi()) {
    Serial.println("Initial Wi-Fi connection failed. Will keep retrying.");
  }
}

// =====================================================================
void loop() {
  if (!ensureWiFiConnected()) {
    Serial.println("WiFi unavailable. Retrying later.");
    delay(5000);
    return;
  }

  Serial.println();
  Serial.println("Initializing microphone...");
  if (!i2sInit()) {
    Serial.println("ERROR: Microphone initialization failed.");
    delay(3000);
    return;
  }

  Serial.println("Recording 5 seconds...");
  bool recOk = recordAudio(wavBuffer + WAV_HEADER_SIZE, PCM_DATA_SIZE);
  i2sDeinit();

  if (!recOk) {
    Serial.println("ERROR: Audio recording failed.");
    delay(3000);
    return;
  }

  writeWavHeader(wavBuffer, PCM_DATA_SIZE);

  if (!ensureWiFiConnected()) {
    Serial.println("WiFi lost before upload.");
    delay(3000);
    return;
  }

  Serial.println("Uploading WAV to BirdNET Cloud...");
  bool uploadOk = uploadWavFile(wavBuffer, WAV_FILE_SIZE);
  Serial.println(uploadOk ? "Cloud upload successful." : "Cloud upload failed.");

  Serial.println("Waiting 5 seconds...");
  delay(5000);
}

// =====================================================================
// Device ID
// =====================================================================
void makeDeviceId() {
  WiFi.mode(WIFI_STA);
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char buf[16];
  snprintf(buf, sizeof(buf), "BM-%02X%02X%02X", mac[3], mac[4], mac[5]);
  deviceId = buf;
}

// =====================================================================
// Saved credentials (NVS flash)
// =====================================================================
bool loadCredentials() {
  Preferences prefs;
  prefs.begin("wifi", true);   // read-only
  savedSsid = prefs.getString("ssid", "");
  savedPass = prefs.getString("pass", "");
  prefs.end();
  return savedSsid.length() > 0;
}

void saveCredentials(const String &ssid, const String &pass) {
  Preferences prefs;
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

void clearCredentials() {
  Preferences prefs;
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.end();
  savedSsid = "";
  savedPass = "";
}

// =====================================================================
// Wi-Fi station connection
// =====================================================================
bool connectWiFi() {
  Serial.println("Preparing WiFi connection...");

  WiFi.disconnect(true, false);
  delay(1000);
  WiFi.mode(WIFI_STA);
  delay(500);
  WiFi.setAutoReconnect(true);

  Serial.print("Connecting to: ");
  Serial.println(savedSsid);
  WiFi.begin(savedSsid.c_str(), savedPass.c_str());

  unsigned long startTime = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - startTime >= WIFI_TIMEOUT_MS) {
      Serial.println();
      Serial.printf("WiFi timeout. status=%d\n", WiFi.status());
      return false;
    }
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.println("WiFi connected!");
  Serial.print("IP address: ");
  Serial.println(WiFi.localIP());
  Serial.print("Signal strength: ");
  Serial.print(WiFi.RSSI());
  Serial.println(" dBm");
  wifiFailures = 0;
  return true;
}

bool ensureWiFiConnected() {
  if (WiFi.status() == WL_CONNECTED) {
    wifiFailures = 0;
    return true;
  }

  Serial.println("WiFi disconnected.");
  if (connectWiFi()) {
    return true;
  }

  wifiFailures++;
  if (wifiFailures >= MAX_WIFI_FAILURES_BEFORE_SETUP) {
    Serial.println("Wi-Fi keeps failing. Starting setup mode.");
    runSetupPortal();   // does not return
  }
  return false;
}

// =====================================================================
// Setup mode: hotspot + web page
// =====================================================================
void runSetupPortal() {
  String apName = "BirdMonitor-" + deviceId.substring(3);

  WiFi.disconnect(true, false);
  delay(500);
  WiFi.mode(WIFI_AP_STA);
  delay(500);

  networkOptions = buildNetworkOptions();

  WiFi.softAP(apName.c_str(), SETUP_AP_PASSWORD);
  delay(500);

  Serial.println();
  Serial.println("SETUP MODE");
  Serial.print("Connect your phone to Wi-Fi: ");
  Serial.println(apName);
  Serial.print("Password: ");
  Serial.println(SETUP_AP_PASSWORD);
  Serial.print("Then open: http://");
  Serial.println(WiFi.softAPIP());

  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/save", HTTP_POST, handleSave);
  webServer.onNotFound(handleRedirect);
  webServer.begin();

  unsigned long setupStart = millis();
  while (true) {
    webServer.handleClient();
    if (millis() - setupStart > SETUP_TIMEOUT_MS) {
      Serial.println("Setup timed out. Restarting to retry saved Wi-Fi.");
      delay(500);
      ESP.restart();
    }
    delay(10);
  }
}

String buildNetworkOptions() {
  String out;
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) {
    String name = WiFi.SSID(i);
    if (name.length() == 0) {
      continue;
    }
    out += "<option value='" + htmlEscape(name) + "'>";
  }
  WiFi.scanDelete();
  return out;
}

String htmlEscape(const String &text) {
  String out;
  for (size_t i = 0; i < text.length(); i++) {
    char c = text[i];
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c; break;
    }
  }
  return out;
}

void handleRoot() {
  String html;
  html += "<!DOCTYPE html><html><head>";
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<title>BirdMonitor setup</title></head>";
  html += "<body style='font-family:sans-serif;max-width:420px;margin:2em auto;padding:0 1em'>";
  html += "<h2>BirdMonitor setup</h2>";
  html += "<p>Device: " + htmlEscape(deviceId) + "</p>";
  html += "<form method='POST' action='/save'>";
  html += "<label>Wi-Fi name<br>";
  html += "<input name='ssid' list='nets' required style='width:100%;padding:8px'></label><br><br>";
  html += "<datalist id='nets'>" + networkOptions + "</datalist>";
  html += "<label>Wi-Fi password<br>";
  html += "<input name='pass' type='password' style='width:100%;padding:8px'></label><br><br>";
  html += "<button type='submit' style='padding:10px 20px'>Save and connect</button>";
  html += "</form>";
  html += "<p style='color:#666'>Use a 2.4 GHz network. The device restarts after saving.</p>";
  html += "</body></html>";
  webServer.send(200, "text/html", html);
}

void handleSave() {
  String ssid = webServer.arg("ssid");
  String pass = webServer.arg("pass");
  ssid.trim();

  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 63) {
    webServer.send(400, "text/html",
                   "<p>Wi-Fi name or password is the wrong length. <a href='/'>Back</a></p>");
    return;
  }

  saveCredentials(ssid, pass);
  webServer.send(200, "text/html",
                 "<h2>Saved</h2><p>The device is restarting and will connect to your Wi-Fi.</p>");
  Serial.println("Credentials saved. Restarting...");
  delay(1500);
  ESP.restart();
}

void handleRedirect() {
  webServer.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/", true);
  webServer.send(302, "text/plain", "");
}

// =====================================================================
// I2S (ICS43434)
// =====================================================================
bool i2sInit() {
  i2s_config_t config = {};
  config.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX);
  config.sample_rate = SAMPLE_RATE;
  config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  config.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  config.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  config.dma_buf_count = 8;
  config.dma_buf_len = 256;
  config.use_apll = false;
  config.tx_desc_auto_clear = false;
  config.fixed_mclk = 0;

  esp_err_t result = i2s_driver_install(I2S_PORT, &config, 0, NULL);
  if (result != ESP_OK) {
    Serial.printf("I2S installation error: %d\n", result);
    return false;
  }

  i2s_pin_config_t pins = {};
  pins.bck_io_num = I2S_BCLK_PIN;
  pins.ws_io_num = I2S_WS_PIN;
  pins.data_out_num = I2S_PIN_NO_CHANGE;
  pins.data_in_num = I2S_DOUT_PIN;

  result = i2s_set_pin(I2S_PORT, &pins);
  if (result != ESP_OK) {
    Serial.printf("I2S pin error: %d\n", result);
    i2s_driver_uninstall(I2S_PORT);
    return false;
  }

  i2s_zero_dma_buffer(I2S_PORT);
  Serial.println("I2S microphone ready.");
  return true;
}

void i2sDeinit() {
  i2s_driver_uninstall(I2S_PORT);
}

// =====================================================================
// Recording
// =====================================================================
bool recordAudio(uint8_t *pcmDestination, uint32_t pcmDataSize) {
  static int32_t rawBuffer[I2S_READ_CHUNK_SAMPLES];
  int16_t *pcm16 = (int16_t *)pcmDestination;
  uint32_t targetSamples = pcmDataSize / (BITS_PER_SAMPLE / 8);
  uint32_t samplesCollected = 0;

  unsigned long recordStart = millis();
  const unsigned long maxRecordTimeMs = (RECORD_SECONDS * 1000UL) + 10000UL;

  while (samplesCollected < targetSamples) {
    if (millis() - recordStart > maxRecordTimeMs) {
      Serial.println("Audio recording timeout.");
      return false;
    }

    size_t bytesRead = 0;
    esp_err_t result = i2s_read(I2S_PORT, (void *)rawBuffer,
                                sizeof(rawBuffer), &bytesRead, pdMS_TO_TICKS(1000));
    if (result != ESP_OK) {
      Serial.printf("I2S read error: %d\n", result);
      return false;
    }
    if (bytesRead == 0) {
      continue;
    }

    int samplesRead = bytesRead / sizeof(int32_t);
    for (int i = 0; i < samplesRead && samplesCollected < targetSamples; i++) {
      int32_t shifted = rawBuffer[i] >> I2S_SHIFT;
      int32_t boosted = (int32_t)(shifted * GAIN_FACTOR);

      if (boosted > 32767) boosted = 32767;
      if (boosted < -32768) boosted = -32768;

      pcm16[samplesCollected] = (int16_t)boosted;
      samplesCollected++;
    }
  }

  Serial.printf("Collected %lu audio samples.\n", (unsigned long)samplesCollected);
  return (samplesCollected * sizeof(int16_t)) == pcmDataSize;
}

// =====================================================================
// WAV header
// =====================================================================
void writeWavHeader(uint8_t *buffer, uint32_t pcmDataSize) {
  uint32_t byteRate = SAMPLE_RATE * NUM_CHANNELS * (BITS_PER_SAMPLE / 8);
  uint16_t blockAlign = NUM_CHANNELS * (BITS_PER_SAMPLE / 8);
  uint32_t chunkSize = 36 + pcmDataSize;

  memcpy(buffer + 0, "RIFF", 4);
  memcpy(buffer + 4, &chunkSize, 4);
  memcpy(buffer + 8, "WAVE", 4);

  memcpy(buffer + 12, "fmt ", 4);
  uint32_t fmtChunkSize = 16;
  memcpy(buffer + 16, &fmtChunkSize, 4);
  uint16_t audioFormat = 1;
  memcpy(buffer + 20, &audioFormat, 2);
  uint16_t numChannels = NUM_CHANNELS;
  memcpy(buffer + 22, &numChannels, 2);
  uint32_t sampleRate = SAMPLE_RATE;
  memcpy(buffer + 24, &sampleRate, 4);
  memcpy(buffer + 28, &byteRate, 4);
  memcpy(buffer + 32, &blockAlign, 2);
  uint16_t bitsPerSample = BITS_PER_SAMPLE;
  memcpy(buffer + 34, &bitsPerSample, 2);

  memcpy(buffer + 36, "data", 4);
  memcpy(buffer + 40, &pcmDataSize, 4);
}

// =====================================================================
// HTTP multipart upload (device_id + file)
// Returns true only if the server reports status "success".
// =====================================================================
bool uploadWavFile(uint8_t *fileBuffer, size_t fileSize) {
  WiFiClient client;
  client.setTimeout(HTTP_RESPONSE_TIMEOUT_MS / 1000);

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi not connected.");
    return false;
  }

  Serial.print("WiFi signal (RSSI): ");
  Serial.println(WiFi.RSSI());

  const int maxConnectAttempts = 3;
  bool connected = false;
  for (int attempt = 1; attempt <= maxConnectAttempts; attempt++) {
    Serial.printf("Connecting to server (attempt %d/%d)...\n", attempt, maxConnectAttempts);
    if (client.connect(SERVER_HOST, SERVER_PORT, HTTP_CONNECT_TIMEOUT_MS)) {
      connected = true;
      break;
    }
    Serial.println("Connect attempt failed, retrying...");
    client.stop();
    delay(500);
  }
  if (!connected) {
    Serial.println("Server connection failed.");
    return false;
  }

  const char *boundary = "----BirdMonitorBoundary7MA4YWxkTrZu0gW";

  String bodyHeader;
  bodyHeader += "--";
  bodyHeader += boundary;
  bodyHeader += "\r\n";
  bodyHeader += "Content-Disposition: form-data; name=\"device_id\"\r\n\r\n";
  bodyHeader += deviceId;
  bodyHeader += "\r\n--";
  bodyHeader += boundary;
  bodyHeader += "\r\n";
  bodyHeader += "Content-Disposition: form-data; name=\"file\"; filename=\"bird.wav\"\r\n";
  bodyHeader += "Content-Type: audio/wav\r\n\r\n";

  String bodyFooter;
  bodyFooter += "\r\n--";
  bodyFooter += boundary;
  bodyFooter += "--\r\n";

  size_t contentLength = bodyHeader.length() + fileSize + bodyFooter.length();

  client.print("POST ");
  client.print(SERVER_PATH);
  client.print(" HTTP/1.1\r\n");
  client.print("Host: ");
  client.print(SERVER_HOST);
  client.print(":");
  client.print(SERVER_PORT);
  client.print("\r\n");
  client.print("User-Agent: XIAO-ESP32S3-BirdMonitor\r\n");
  client.print("Content-Type: multipart/form-data; boundary=");
  client.print(boundary);
  client.print("\r\n");
  client.print("Content-Length: ");
  client.print(contentLength);
  client.print("\r\n");
  client.print("Connection: close\r\n\r\n");

  client.print(bodyHeader);

  const size_t chunkSize = 1024;
  size_t offset = 0;
  while (offset < fileSize) {
    size_t toWrite = min(chunkSize, fileSize - offset);
    size_t written = client.write(fileBuffer + offset, toWrite);
    if (written != toWrite) {
      Serial.printf("Audio transmission error (wrote %u of %u at offset %u).\n",
                    (unsigned)written, (unsigned)toWrite, (unsigned)offset);
      client.stop();
      return false;
    }
    offset += written;
  }

  client.print(bodyFooter);

  Serial.println("Waiting for BirdNET response...");
  uint32_t responseStart = millis();
  while (!client.available()) {
    if (millis() - responseStart > HTTP_RESPONSE_TIMEOUT_MS) {
      Serial.println("Server response timeout.");
      client.stop();
      return false;
    }
    if (!client.connected()) {
      break;
    }
    delay(50);
  }
  if (!client.available()) {
    Serial.println("No server response.");
    client.stop();
    return false;
  }

  String statusLine = client.readStringUntil('\n');
  Serial.print("HTTP status: ");
  Serial.println(statusLine);
  bool httpOk = statusLine.indexOf(" 200 ") >= 0 || statusLine.indexOf(" 201 ") >= 0;

  // Skip response headers
  while (client.connected() || client.available()) {
    String line = client.readStringUntil('\n');
    if (line == "\r" || line.length() == 0) {
      break;
    }
  }

  // Read body
  String responseBody;
  while (client.connected() || client.available()) {
    while (client.available()) {
      responseBody += (char)client.read();
    }
    if (millis() - responseStart > HTTP_RESPONSE_TIMEOUT_MS) {
      break;
    }
    delay(10);
  }

  Serial.println("BirdNET response:");
  Serial.println(responseBody);

  bool birdnetOk = false;
  if (httpOk) {
    birdnetOk = printTopDetection(responseBody);
  }

  client.stop();
  return httpOk && birdnetOk;
}

// =====================================================================
// JSON response
// Returns true only if the server reports status "success".
// =====================================================================
bool printTopDetection(const String &jsonBody) {
  StaticJsonDocument<4096> doc;
  DeserializationError error = deserializeJson(doc, jsonBody);

  if (error) {
    Serial.print("JSON error: ");
    Serial.println(error.c_str());
    return false;
  }

  const char *status = doc["status"] | "";
  if (strcmp(status, "success") != 0) {
    Serial.print("Server reported an error: ");
    Serial.println(doc["message"] | "(no message)");
    return false;
  }

  int total = doc["total_detections"] | 0;
  Serial.print("Total detections: ");
  Serial.println(total);

  if (total <= 0) {
    Serial.println("No detections returned.");
    return true;
  }

  JsonObject top = doc["top_detection"];
  if (top.isNull()) {
    Serial.println("No top detection available.");
    return true;
  }

  const char *species = top["species"] | "Unknown";
  const char *scientific = top["scientific_name"] | "Unknown";
  float confidence = top["confidence"] | 0.0f;

  Serial.println();
  Serial.println("======= BIRD DETECTED =======");
  Serial.print("Species: ");
  Serial.println(species);
  Serial.print("Scientific name: ");
  Serial.println(scientific);
  Serial.print("Confidence: ");
  Serial.println(confidence, 4);
  Serial.println("=============================");
  return true;
}
