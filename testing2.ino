/*
  ESP32-S3-WROOM-2 + INMP441 I2S Microphone
  -> Records 5 seconds of 16kHz / 16-bit / mono audio
  -> Builds a valid WAV file in memory (PSRAM if available, else heap)
  -> Uploads it via HTTP multipart/form-data POST (field name "file")
     to your own Oracle Cloud FastAPI server: http://92.5.108.238:8000/upload
  -> Prints the server's JSON response over Serial
  -> Automatically reconnects WiFi if it drops

  Wiring (INMP441 -> ESP32-S3):
    VCC  -> 3.3V
    GND  -> GND
    BCLK -> GPIO 8
    LRCL -> GPIO 46
    DOUT -> GPIO 3
    L/R  -> GND   (selects LEFT channel; matches I2S_CHANNEL_FMT_ONLY_LEFT below)

  Target: Arduino-ESP32 core v2.x (legacy driver/i2s.h API).
  No BirdWeather, no station tokens, no Bearer auth — everything goes
  only to your own FastAPI /upload endpoint.
*/

#include <WiFi.h>
#include <driver/i2s.h>

// ============ CONFIGURATION ============
#define WIFI_SSID       "arafat"
#define WIFI_PASSWORD   "12121212"

#define SERVER_HOST     "92.5.108.238"
#define SERVER_PORT     8000
#define SERVER_PATH     "/upload"

// I2S microphone pins
#define I2S_BCLK_PIN    8
#define I2S_WS_PIN      46
#define I2S_DOUT_PIN    3
#define I2S_PORT        I2S_NUM_0

// Audio format
#define SAMPLE_RATE       16000
#define RECORD_SECONDS    5
#define BITS_PER_SAMPLE   16      // final WAV bit depth
#define NUM_CHANNELS      1       // mono

#define WAV_HEADER_SIZE   44
#define PCM_DATA_SIZE     (SAMPLE_RATE * RECORD_SECONDS * NUM_CHANNELS * (BITS_PER_SAMPLE / 8))
#define WAV_FILE_SIZE     (WAV_HEADER_SIZE + PCM_DATA_SIZE)

// ---- Gain settings ----
// I2S_SHIFT: how far to shift the raw 32-bit sample down before treating it as 16-bit.
//   Smaller shift = louder but more clip risk. Typical INMP441 values: 8-14.
//   Start at 11 and adjust after testing a real recording.
#define I2S_SHIFT         11
// Extra digital gain multiplier applied after the shift. 1.0 = no extra gain.
// Raise gradually (e.g. 1.5, 2.0, 3.0) if it's still too quiet; watch for clipping/distortion.
#define GAIN_FACTOR        2.0f

#define I2S_READ_CHUNK_SAMPLES  512  // raw 32-bit samples per i2s_read()

#define WIFI_CONNECT_TIMEOUT_MS   15000
#define WIFI_MAX_RECONNECT_TRIES  5
#define HTTP_CONNECT_TIMEOUT_MS   10000
#define HTTP_RESPONSE_TIMEOUT_MS  15000

// ============ GLOBALS ============
uint8_t *wavBuffer = nullptr;

// ============ FORWARD DECLARATIONS ============
bool connectWiFi();
bool ensureWiFiConnected();
bool i2sInit();
void i2sDeinit();
void writeWavHeader(uint8_t *buffer, uint32_t pcmDataSize);
bool recordAudio(uint8_t *pcmDestination, uint32_t pcmDataSize);
bool uploadWavFile(uint8_t *fileBuffer, size_t fileSize);

// =====================================================================
void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println();
  Serial.println("Booting...");

  // ---- Allocate WAV buffer: PSRAM first, heap fallback ----
  if (psramFound()) {
    wavBuffer = (uint8_t *)heap_caps_malloc(WAV_FILE_SIZE, MALLOC_CAP_SPIRAM);
  }
  if (!wavBuffer) {
    wavBuffer = (uint8_t *)malloc(WAV_FILE_SIZE);
  }
  if (!wavBuffer) {
    Serial.println("Memory Error");
    Serial.println("Could not allocate WAV buffer. Halting.");
    while (true) {
      delay(1000);
    }
  }

  Serial.println("Connecting WiFi...");
  if (!connectWiFi()) {
    Serial.println("WiFi Failed");
  }
}

// =====================================================================
void loop() {
  if (!ensureWiFiConnected()) {
    Serial.println("WiFi Failed");
    delay(5000);
    return;
  }

  Serial.println("Initializing microphone...");
  if (!i2sInit()) {
    Serial.println("Microphone Failed");
    delay(3000);
    return;
  }

  Serial.println("Recording...");
  bool recOk = recordAudio(wavBuffer + WAV_HEADER_SIZE, PCM_DATA_SIZE);
  i2sDeinit();

  if (!recOk) {
    Serial.println("Microphone Failed");
    delay(3000);
    return;
  }

  Serial.println("Creating WAV...");
  writeWavHeader(wavBuffer, PCM_DATA_SIZE);

  if (!ensureWiFiConnected()) {
    Serial.println("WiFi Failed");
    delay(3000);
    return;
  }

  Serial.println("Uploading...");
  bool uploadOk = uploadWavFile(wavBuffer, WAV_FILE_SIZE);

  if (uploadOk) {
    Serial.println("Upload complete.");
  } else {
    Serial.println("Upload Failed");
  }

  Serial.println("Waiting...");
  delay(5000);
}

// =====================================================================
// WiFi
// =====================================================================
bool connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  uint32_t startAttempt = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - startAttempt > WIFI_CONNECT_TIMEOUT_MS) {
      return false;
    }
    delay(300);
    Serial.print(".");
  }

  Serial.println();
  Serial.println("Connected");
  Serial.println("IP Address:");
  Serial.println(WiFi.localIP());
  return true;
}

bool ensureWiFiConnected() {
  if (WiFi.status() == WL_CONNECTED) {
    return true;
  }

  Serial.println("Connecting WiFi...");
  for (int attempt = 1; attempt <= WIFI_MAX_RECONNECT_TRIES; attempt++) {
    WiFi.disconnect();
    delay(200);
    if (connectWiFi()) {
      return true;
    }
    delay(1000);
  }

  return false;
}

// =====================================================================
// I2S
// =====================================================================
bool i2sInit() {
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,   // INMP441 sends 24-bit data in a 32-bit frame
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,    // L/R tied to GND -> left channel
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = false,
    .fixed_mclk = 0
  };

  i2s_pin_config_t pin_config = {
    .bck_io_num = I2S_BCLK_PIN,
    .ws_io_num = I2S_WS_PIN,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_DOUT_PIN
  };

  if (i2s_driver_install(I2S_PORT, &i2s_config, 0, NULL) != ESP_OK) {
    return false;
  }
  if (i2s_set_pin(I2S_PORT, &pin_config) != ESP_OK) {
    i2s_driver_uninstall(I2S_PORT);
    return false;
  }

  i2s_zero_dma_buffer(I2S_PORT);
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
  uint32_t targetSamples = pcmDataSize / (BITS_PER_SAMPLE / 8);
  uint32_t samplesCollected = 0;
  int16_t *pcm16 = (int16_t *)pcmDestination;

  uint32_t recordStart = millis();
  const uint32_t maxRecordTimeMs = (RECORD_SECONDS * 1000UL) + 5000UL;

  while (samplesCollected < targetSamples) {
    if (millis() - recordStart > maxRecordTimeMs) {
      return false;
    }

    size_t bytesRead = 0;
    esp_err_t result = i2s_read(I2S_PORT, (void *)rawBuffer,
                                 sizeof(rawBuffer), &bytesRead, pdMS_TO_TICKS(1000));
    if (result != ESP_OK) {
      return false;
    }
    if (bytesRead == 0) {
      continue;
    }

    int samplesRead = bytesRead / sizeof(int32_t);
    for (int i = 0; i < samplesRead && samplesCollected < targetSamples; i++) {
      // 24-bit valid data left-justified in a 32-bit slot -> shift down to 16-bit PCM range,
      // then apply extra digital gain, then clamp to avoid overflow/distortion.
      int32_t sample32 = rawBuffer[i];
      int32_t shifted = sample32 >> I2S_SHIFT;
      int32_t boosted = (int32_t)(shifted * GAIN_FACTOR);

      if (boosted > 32767) boosted = 32767;
      if (boosted < -32768) boosted = -32768;

      pcm16[samplesCollected] = (int16_t)boosted;
      samplesCollected++;
    }
  }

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
  uint16_t audioFormat = 1; // PCM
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
// HTTP multipart upload -> your own FastAPI server ONLY
// =====================================================================
bool uploadWavFile(uint8_t *fileBuffer, size_t fileSize) {
  WiFiClient client;
  client.setTimeout(HTTP_RESPONSE_TIMEOUT_MS);

  if (!client.connect(SERVER_HOST, SERVER_PORT)) {
    Serial.println("HTTP Error");
    return false;
  }

  const char *boundary = "----ESP32S3Boundary7MA4YWxkTrZu0gW";

  String bodyHeader;
  bodyHeader += "--";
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

  client.print("User-Agent: ESP32S3-BirdNET-Client\r\n");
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
      Serial.println("Upload Failed");
      client.stop();
      return false;
    }
    offset += written;
  }

  client.print(bodyFooter);

  uint32_t responseStart = millis();
  while (!client.available()) {
    if (millis() - responseStart > HTTP_RESPONSE_TIMEOUT_MS) {
      Serial.println("HTTP Error");
      client.stop();
      return false;
    }
    delay(50);
  }

  String statusLine = client.readStringUntil('\n');
  Serial.print("HTTP ");
  // Extract just the numeric status code, e.g. "HTTP/1.1 200 OK" -> "200"
  int firstSpace = statusLine.indexOf(' ');
  int secondSpace = statusLine.indexOf(' ', firstSpace + 1);
  if (firstSpace > 0 && secondSpace > firstSpace) {
    Serial.println(statusLine.substring(firstSpace + 1, secondSpace));
  } else {
    Serial.println(statusLine);
  }

  bool statusOk = statusLine.indexOf("200") > 0 || statusLine.indexOf("201") > 0;

  // Skip response headers
  while (client.connected() || client.available()) {
    String line = client.readStringUntil('\n');
    if (line == "\r" || line.length() == 0) {
      break;
    }
  }

  // Read and print JSON body, e.g. {"status":"success","filename":"bird.wav"}
  String responseBody;
  while (client.available()) {
    responseBody += (char)client.read();
  }
  Serial.println(responseBody);

  client.stop();

  if (!statusOk) {
    Serial.println("HTTP Error");
  }

  return statusOk;
}
