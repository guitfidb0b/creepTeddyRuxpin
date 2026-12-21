#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Preferences.h>

#include "AudioTools.h"
#include "MP3DecoderHelix.h" // From codec-helix library
#include "chime.h"           // Embedded local MP3 chime array

using namespace audio_tools;
using namespace libhelix;

#define I2S_BCLK_PIN    8   // Physical pin D5 on Nano ESP32
#define I2S_WS_PIN      9   // Physical pin D6 on Nano ESP32
#define I2S_DOUT_PIN    10  // Physical pin D7 on Nano ESP32
#define EYE_POWER_PIN  4  // GPIO pin driving transistor gate/base
#define MOUTH_IN1      D2  // L293DNE Input 1
#define MOUTH_IN2      D3  // L293DNE Input 2
#define SPEAKING_THRESHOLD  2500 // Audio amplitude threshold for open mouth

// ================================================================
// 1. BLE SERVICE & CHARACTERISTIC UUIDs
// ================================================================
#define SERVICE_UUID           "YOUR-CHARACTERISTIC-HERE"
#define CHARACTERISTIC_SSID    "YOUR-CHARACTERISTIC-HERE"
#define CHARACTERISTIC_PASS    "YOUR-CHARACTERISTIC-HERE"
#define CHARACTERISTIC_TEXT    "YOUR-CHARACTERISTIC-HERE"
#define CHARACTERISTIC_STATUS  "YOUR-CHARACTERISTIC-HERE"

#define MAX_BLE_CONNECTIONS 4 // Allow up to 4 concurrent phone connections

// ================================================================
// 2. CONFIGURATION & STATE VARIABLES
// ================================================================
const char* ELEVENLABS_API_KEY  = "API-KEY";
const char* ELEVENLABS_VOICE_ID = "VOICE-ID";

//IMAP IDLE CONFIG
const char* IMAP_SERVER       = "IMAP-SERVER";
const uint16_t IMAP_PORT      = PORT-NUM;
const char* IMAP_USER         = "TARGET-EMAIL";
const char* IMAP_PASS         = "IMAP-PASS";
const char* TARGET_SENDER     = "SENDER-EMAIL";

Preferences preferences;
BLECharacteristic *pStatusChar = nullptr;

String wifiSSID = "";
String wifiPassword = "";
bool newWifiCredentials = false;

String pendingSpeechText = "";
bool newTextToSpeak = false;

// IMAP IDLE State Machine
WiFiClientSecure imapClient;
enum ImapState { IMAP_DISCONNECTED, IMAP_CONNECTING, IMAP_IDLING, IMAP_FETCHING };
ImapState currentImapState = IMAP_DISCONNECTED;
unsigned long lastIdleKeepAlive = 0;

// Mouth motor stuff
bool lipSyncActive = false;      // Only true during ElevenLabs speech
bool mouthIsOpen = false;
unsigned long lastMouthMoveTime = 0;

void openMouth();
void closeMouth();
void stopMouth();

// ================================================================
// 3. MONO-TO-STEREO ADAPTER CLASS (Fixes 2x Chipmunk Speed)
// ================================================================
class MonoToStereo : public Print {
  Print* dest = nullptr;
public:
  MonoToStereo(Print& output) : dest(&output) {}

  virtual size_t write(uint8_t b) override { 
    return dest ? dest->write(b) : 0; 
  }

  virtual size_t write(const uint8_t* buffer, size_t size) override {
    if (!dest || size == 0) return 0;

    int16_t* in = (int16_t*)buffer;
    size_t sampleCount = size / 2;
    int16_t stereoBuffer[512]; // Holds 256 stereo frames

    // --- LIP SYNC (ELEVENLABS ONLY) ---
    if (lipSyncActive) {
      int32_t maxAmplitude = 0;
      for (size_t i = 0; i < sampleCount; i++) {
        int32_t absVal = abs(in[i]);
        if (absVal > maxAmplitude) maxAmplitude = absVal;
      }

      unsigned long now = millis();
      if (maxAmplitude > SPEAKING_THRESHOLD) {
        if (!mouthIsOpen && (now - lastMouthMoveTime > 80)) {
          openMouth();
          lastMouthMoveTime = now;
        }
      } else {
        if (mouthIsOpen && (now - lastMouthMoveTime > 80)) {
          closeMouth();
          lastMouthMoveTime = now;
        }
      }
    }

    size_t processed = 0;
    while (processed < sampleCount) {
      size_t batch = (sampleCount - processed > 256) ? 256 : (sampleCount - processed);
      for (size_t k = 0; k < batch; k++) {
        int16_t sample = in[processed + k];
        stereoBuffer[k * 2]     = sample; // Left Channel
        stereoBuffer[k * 2 + 1] = sample; // Right Channel
      }
      dest->write((const uint8_t*)stereoBuffer, batch * 4);
      processed += batch;
    }
    return size;
  }
};

// ================================================================
// 4. AUDIO PIPELINE OBJECT POINTERS
// ================================================================
I2SStream* i2s = nullptr;
MonoToStereo* adapter = nullptr;
MP3DecoderHelix* decoder = nullptr;

void speakElevenLabs(const String& text);
void playLocalChime();
void updateImapIdle();

// Helper to push real-time updates over BLE Notifications
void updateWifiStatus(const String& statusMsg) {
  Serial.printf("[Wi-Fi Status] %s\n", statusMsg.c_str());
  if (pStatusChar) {
    pStatusChar->setValue(statusMsg.c_str());
    pStatusChar->notify(); // Push notification to all connected BLE devices
  }
}

// ================================================================
// 5. BLE CALLBACK HANDLERS
// ================================================================
class ServerCallbacks: public BLEServerCallbacks {
    void onConnect(BLEServer* pServer, esp_ble_gatts_cb_param_t* param) override {
      uint32_t count = pServer->getConnectedCount();
      Serial.printf(">>> BLE Client Connected! Active devices: %d / %d\n", count, MAX_BLE_CONNECTIONS);

      // Immediately notify the newly connected client of current Wi-Fi status
      if (WiFi.status() == WL_CONNECTED) {
        updateWifiStatus("CONNECTED: " + WiFi.localIP().toString());
      } else {
        updateWifiStatus("DISCONNECTED");
      }

      // Re-enable advertising if available connection slots remain
      if (count < MAX_BLE_CONNECTIONS) {
        BLEDevice::startAdvertising();
        Serial.println(">>> Continuous advertising active for additional phones...");
      } else {
        Serial.println(">>> Maximum BLE connection limit reached (4 devices).");
      }
    }

    void onDisconnect(BLEServer* pServer) override {
      uint32_t count = pServer->getConnectedCount();
      Serial.printf(">>> BLE Client Disconnected! Active devices remaining: %d\n", count);
      
      // Always restart advertising when a connection slot frees up
      BLEDevice::startAdvertising();
      Serial.println(">>> Advertising restarted for new connections.");
    }
};

class SSIDCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic) override {
      String rxValue = pCharacteristic->getValue().c_str();
      rxValue.trim();
      if (rxValue.length() > 0) {
        wifiSSID = rxValue;
        Serial.println("[BLE] Received Wi-Fi SSID: " + wifiSSID);
      }
    }
};

class PassCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic) override {
      String rxValue = pCharacteristic->getValue().c_str();
      rxValue.trim();
      if (rxValue.length() > 0) {
        wifiPassword = rxValue;
        newWifiCredentials = true;
        Serial.println("[BLE] Received Wi-Fi Password. Triggering Wi-Fi connection...");
      }
    }
};

class TextCallbacks: public BLECharacteristicCallbacks {
    void onWrite(BLECharacteristic *pCharacteristic) override {
      String rxValue = pCharacteristic->getValue().c_str();
      rxValue.trim();
      if (rxValue.length() > 0) {
        pendingSpeechText = "[whispers] [slowly] " + rxValue;
        newTextToSpeak = true;
        Serial.println("[BLE] Received Speech Text: " + pendingSpeechText);
      }
    }
};

// ================================================================
// 6. SETUP
// ================================================================
void setup() {
  Serial.begin(115200);

  pinMode(EYE_POWER_PIN, OUTPUT);
  digitalWrite(EYE_POWER_PIN, LOW); // Start with eyes dark/off
  pinMode(MOUTH_IN1, OUTPUT);
  pinMode(MOUTH_IN2, OUTPUT);
  closeMouth();
  delay(100);
  stopMouth();
  unsigned long start = millis();
  while (!Serial && (millis() - start < 3000)) { delay(10); }
  delay(500);

  Serial.println("\n--- Teddy Ruxpin BLE Provisioning & Speech Engine ---");

  // Initialize Audio Hardware Pipeline
  i2s = new I2SStream();
  adapter = new MonoToStereo(*i2s);
  decoder = new MP3DecoderHelix(*adapter);

  auto cfg = i2s->defaultConfig(TX_MODE);
  cfg.pin_bck = I2S_BCLK_PIN;
  cfg.pin_ws = I2S_WS_PIN;
  cfg.pin_data = I2S_DOUT_PIN;
  cfg.sample_rate = 44100;
  cfg.channels = 2;
  cfg.bits_per_sample = 16;
  i2s->begin(cfg);

  decoder->begin();

  // 2. Initialize BLE Server & GATT Services
  BLEDevice::init("Teddy-Ruxpin-BLE");
  BLEServer *pServer = BLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  BLEService *pService = pServer->createService(SERVICE_UUID);

  // SSID Characteristic
  BLECharacteristic *pSSIDChar = pService->createCharacteristic(
    CHARACTERISTIC_SSID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE
  );
  pSSIDChar->setCallbacks(new SSIDCallbacks());
  BLEDescriptor *pSSIDDesc = new BLEDescriptor(BLEUUID((uint16_t)0x2901));
  pSSIDDesc->setValue("Wi-Fi SSID");
  pSSIDChar->addDescriptor(pSSIDDesc);

  // Password Characteristic
  BLECharacteristic *pPassChar = pService->createCharacteristic(
    CHARACTERISTIC_PASS,
    BLECharacteristic::PROPERTY_WRITE
  );
  pPassChar->setCallbacks(new PassCallbacks());
  BLEDescriptor *pPassDesc = new BLEDescriptor(BLEUUID((uint16_t)0x2901));
  pPassDesc->setValue("Wi-Fi Password");
  pPassChar->addDescriptor(pPassDesc);

  // Text-To-Speech Characteristic
  BLECharacteristic *pTextChar = pService->createCharacteristic(
    CHARACTERISTIC_TEXT,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE
  );
  pTextChar->setCallbacks(new TextCallbacks());
  BLEDescriptor *pTextDesc = new BLEDescriptor(BLEUUID((uint16_t)0x2901));
  pTextDesc->setValue("Speech Text");
  pTextChar->addDescriptor(pTextDesc);

  // Wi-Fi Status Characteristic (Supports Read + Notify)
  pStatusChar = pService->createCharacteristic(
    CHARACTERISTIC_STATUS,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY
  );
  BLEDescriptor *pStatusDesc = new BLEDescriptor(BLEUUID((uint16_t)0x2901));
  pStatusDesc->setValue("Wi-Fi Status");
  pStatusChar->addDescriptor(pStatusDesc);
  pStatusChar->addDescriptor(new BLE2902()); // Enables mobile notifications

  pService->start();

  // Multi-Device Advertising Setup
  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  pAdvertising->setMinPreferred(0x06); // Connection parameter optimizations for iOS/Android
  pAdvertising->setMinPreferred(0x12);

  BLEDevice::startAdvertising();
  Serial.println("BLE Active! Up to 4 devices can connect simultaneously to 'Teddy-Ruxpin-BLE'.");

  // Read NVS Saved Credentials & Auto-Connect
  preferences.begin("wifi-config", true); // Open namespace in read-only mode
  wifiSSID = preferences.getString("ssid", "");
  wifiPassword = preferences.getString("pass", "");
  preferences.end();

  if (wifiSSID.length() > 0) {
    Serial.printf("\nFound saved Wi-Fi credentials for SSID: %s. Attempting auto-connect...\n", wifiSSID.c_str());
    updateWifiStatus("CONNECTING...");

    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSSID.c_str(), wifiPassword.c_str());

    int retries = 0;
    while (WiFi.status() != WL_CONNECTED && retries < 15) { // 7.5 second window
      delay(500);
      Serial.print(".");
      retries++;
    }

    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("\nAuto-connected to Wi-Fi!");
      Serial.print("IP Address: ");
      Serial.println(WiFi.localIP());
      updateWifiStatus("CONNECTED: " + WiFi.localIP().toString());
      playLocalChime();
    } else {
      Serial.println("\nFailed to auto-connect with saved credentials. Waiting for BLE provisioning...");
      updateWifiStatus("DISCONNECTED");
    }
  } else {
    Serial.println("\nNo saved Wi-Fi credentials found in NVS. Use BLE to configure network.");
    updateWifiStatus("NO_CREDENTIALS");
  }
}

// ================================================================
// 7. MAIN LOOP
// ================================================================
void loop() {
  // Task 1: Connect to Wi-Fi when new credentials arrive via BLE
  if (newWifiCredentials && wifiSSID.length() > 0) {
    newWifiCredentials = false;
    Serial.printf("\nConnecting to Wi-Fi SSID: %s...\n", wifiSSID.c_str());

    // Save to ESP32 NVS Flash Memory
    preferences.begin("wifi-config", false); // Open namespace in read/write mode
    preferences.putString("ssid", wifiSSID);
    preferences.putString("pass", wifiPassword);
    preferences.end();
    Serial.println("Saved Wi-Fi credentials to NVS!");

    updateWifiStatus("CONNECTING...");

    WiFi.disconnect();
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(wifiSSID.c_str(), wifiPassword.c_str());

    int retries = 0;
    while (WiFi.status() != WL_CONNECTED && retries < 20) {
      delay(500);
      Serial.print(".");
      retries++;
    }

    if (WiFi.status() == WL_CONNECTED) {
      Serial.println("\nWi-Fi Connected!");
      Serial.print("IP: ");
      Serial.println(WiFi.localIP());
      updateWifiStatus("CONNECTED: " + WiFi.localIP().toString());
      playLocalChime();
    } else {
      Serial.println("\nWi-Fi Connection Failed. Please check SSID/Password.");
      updateWifiStatus("DISCONNECTED");
    }
  }

  // Speak text received via BLE
  if (newTextToSpeak) {
    newTextToSpeak = false;
    if (WiFi.status() == WL_CONNECTED) {
      digitalWrite(EYE_POWER_PIN, HIGH);
      delay(1000); // Short delay for display/backlight stabilization
      speakElevenLabs(pendingSpeechText);
      delay(1000);
      digitalWrite(EYE_POWER_PIN, LOW);
    } else {
      Serial.println("Cannot speak yet: Wi-Fi is not connected! Write SSID and Password over BLE first.");
      updateWifiStatus("DISCONNECTED");
    }
  }

  // Handle Non-Blocking IMAP IDLE Push Engine
  if (WiFi.status() == WL_CONNECTED) {
    updateImapIdle();
  } else {
    currentImapState = IMAP_DISCONNECTED;
  }

  delay(10);
}

// ================================================================
// EMAIL BODY CLEANER HELPER
// ================================================================
String cleanEmailBody(String raw) {
  // 1. Skip HTTP/IMAP header lines by finding the blank line separator
  int bodyStart = raw.indexOf("\r\n\r\n");
  if (bodyStart != -1) {
    raw = raw.substring(bodyStart + 4);
  } else {
    bodyStart = raw.indexOf("\n\n");
    if (bodyStart != -1) raw = raw.substring(bodyStart + 2);
  }

  // 2. Strip trailing IMAP command completion tags
  int okIdx = raw.indexOf("A5 OK");
  if (okIdx != -1) raw = raw.substring(0, okIdx);

  // 3. Strip standard email signature lines (-- \n or --\n)
  int sigIdx = raw.indexOf("\n-- ");
  if (sigIdx == -1) sigIdx = raw.indexOf("\n--");
  if (sigIdx == -1) sigIdx = raw.indexOf("\r\n--");
  if (sigIdx != -1) {
    raw = raw.substring(0, sigIdx);
  }

  // 4. Strip quoted reply history ("On [Date] ... wrote:")
  int quoteIdx = raw.indexOf("\nOn ");
  if (quoteIdx == -1) quoteIdx = raw.indexOf("\r\nOn ");
  if (quoteIdx != -1) {
    raw = raw.substring(0, quoteIdx);
  }

  // 5. Trim residual whitespace
  raw.trim();
  return raw;
}

// ================================================================
// IMAP IDLE PUSH ENGINE
// ================================================================
void updateImapIdle() {
  switch (currentImapState) {

    case IMAP_DISCONNECTED: {
      Serial.println("[IMAP] Opening TLS socket to Gmail for Push IDLE...");
      imapClient.setInsecure();
      imapClient.setTimeout(5);

      if (imapClient.connect(IMAP_SERVER, IMAP_PORT)) {
        currentImapState = IMAP_CONNECTING;
        
        delay(300);
        while (imapClient.available()) imapClient.readStringUntil('\n');

        // A1 LOGIN
        String loginCmd = "A1 LOGIN \"" + String(IMAP_USER) + "\" \"" + String(IMAP_PASS) + "\"\r\n";
        imapClient.print(loginCmd);
        delay(1000);
        while (imapClient.available()) imapClient.readStringUntil('\n');

        // A2 SELECT INBOX
        imapClient.print("A2 SELECT INBOX\r\n");
        delay(1000);
        while (imapClient.available()) imapClient.readStringUntil('\n');

        // A3 START IDLE
        Serial.println("[IMAP] Entering IDLE push mode (listening for new emails)...");
        imapClient.print("A3 IDLE\r\n");
        lastIdleKeepAlive = millis();
        currentImapState = IMAP_IDLING;
      } else {
        Serial.println("[IMAP] Connection failed. Retrying in next loop...");
        delay(2000);
      }
      break;
    }

    case IMAP_IDLING: {
      // 1. Check for Incoming Push Notifications from Gmail
      if (imapClient.available()) {
        String line = imapClient.readStringUntil('\n');
        line.trim();
        Serial.println("[IMAP Push Signal] " + line);

        if (line.indexOf("EXISTS") != -1 || line.indexOf("RECENT") != -1) {
          Serial.println("[IMAP] New email signal detected!");

          // Extract sequence number directly from "* X EXISTS"
          int pushedSeqNum = -1;
          int existsIdx = line.indexOf("EXISTS");
          if (existsIdx != -1) {
            String numStr = line.substring(1, existsIdx);
            numStr.trim();
            pushedSeqNum = numStr.toInt();
            Serial.printf("[IMAP] Pushed Message Sequence Number: #%d\n", pushedSeqNum);
          }

          // Exit IDLE state to allow command processing
          imapClient.print("DONE\r\n");
          delay(500);
          while (imapClient.available()) imapClient.readStringUntil('\n');

          // Search for UNSEEN email from target sender
          String searchCmd = "A4 SEARCH UNSEEN FROM \"" + String(TARGET_SENDER) + "\"\r\n";
          imapClient.print(searchCmd);
          
          unsigned long searchStart = millis();
          String searchResp = "";
          while (millis() - searchStart < 2500) {
            if (imapClient.available()) {
              String l = imapClient.readStringUntil('\n');
              searchResp += l + "\n";
              if (l.indexOf("A4 OK") != -1 || l.indexOf("A4 NO") != -1) break;
            }
          }

          int targetMsgId = -1;
          int searchIdx = searchResp.indexOf("* SEARCH");
          if (searchIdx != -1) {
            String idStr = searchResp.substring(searchIdx + 8);
            idStr.trim();
            int spaceIdx = idStr.lastIndexOf(' ');
            if (spaceIdx != -1) idStr = idStr.substring(spaceIdx + 1);
            targetMsgId = idStr.toInt();
          }

          // Fallback: If SEARCH UNSEEN yielded nothing, use the pushed sequence number directly
          if (targetMsgId <= 0 && pushedSeqNum > 0) {
            Serial.printf("[IMAP] SEARCH UNSEEN yielded no ID. Using pushed sequence #%d directly...\n", pushedSeqNum);
            targetMsgId = pushedSeqNum;
          }

          // Fetch message body and pass to speech engine
          if (targetMsgId > 0) {
            Serial.printf("[IMAP] Fetching body for Message #%d...\n", targetMsgId);
            String fetchCmd = "A5 FETCH " + String(targetMsgId) + " (BODY[TEXT])\r\n";
            imapClient.print(fetchCmd);
            
            unsigned long fetchStart = millis();
            String bodyRaw = "";
            while (millis() - fetchStart < 3500) {
              if (imapClient.available()) {
                String l = imapClient.readStringUntil('\n');
                bodyRaw += l + "\n";
                if (l.indexOf("A5 OK") != -1 || l.indexOf("A5 NO") != -1) break;
              }
            }

            // Clean headers, signatures, and IMAP tags
            String cleanSpeech = cleanEmailBody(bodyRaw);

            if (cleanSpeech.length() > 250) {
              cleanSpeech = cleanSpeech.substring(0, 250); // Cap length safeguard
            }

            if (cleanSpeech.length() > 0) {
              Serial.println("[IMAP] Speaking cleaned text: \"" + cleanSpeech + "\"");
              digitalWrite(EYE_POWER_PIN, HIGH);
              delay(1000); // Short delay for display/backlight stabilization
              speakElevenLabs(cleanSpeech);
              delay(1000);
              digitalWrite(EYE_POWER_PIN, LOW);
            } else {
              Serial.println("[IMAP] Email body was empty after parsing.");
            }
          } else {
            Serial.println("[IMAP] No valid message sequence ID found to fetch.");
          }

          // Re-enter IDLE push mode
          Serial.println("[IMAP] Re-entering IDLE push mode...");
          imapClient.print("A3 IDLE\r\n");
          lastIdleKeepAlive = millis();
        }
      }

      // 2. Refresh IDLE socket keepalive every 20 minutes (IMAP RFC requirement)
      if (millis() - lastIdleKeepAlive > 1200000) {
        Serial.println("[IMAP] Refreshing IDLE socket keepalive...");
        imapClient.print("DONE\r\n");
        delay(500);
        while (imapClient.available()) imapClient.readStringUntil('\n');
        imapClient.print("A3 IDLE\r\n");
        lastIdleKeepAlive = millis();
      }

      // 3. Reconnect if the socket drops unexpectedly
      if (!imapClient.connected()) {
        Serial.println("[IMAP] Socket dropped. Reconnecting...");
        currentImapState = IMAP_DISCONNECTED;
      }
      break;
    }

    default:
      break;
  }
}

// ================================================================
// AUDIO FUNCTIONS
// ================================================================
void playLocalChime() {
  if (!decoder) return;
   // --- 1. ENSURE MOUTH IS CLOSED BEFORE STARTING ---
  //closeMouth();
  //delay(100);
  //stopMouth();

  Serial.println("\n[Audio] Playing local Wi-Fi chime from flash memory...");

  decoder->begin();
  size_t bytesSent = 0;
  const size_t chunkSize = 256; // Send in 256-byte chunks
  uint8_t buffer[chunkSize];

  while (bytesSent < chime_mp3_len) {
    size_t bytesToRead = (chime_mp3_len - bytesSent > chunkSize) ? chunkSize : (chime_mp3_len - bytesSent);

    // Read bytes directly from ESP32 PROGMEM Flash
    memcpy_P(buffer, chime_mp3 + bytesSent, bytesToRead);

    // Write directly to Helix Decoder
    decoder->write(buffer, bytesToRead);
    bytesSent += bytesToRead;

    delay(1); // Yield to keep system watchdog happy
  }

  Serial.printf("[Audio] Local chime complete (%u bytes played)!\n", bytesSent);
}

void speakElevenLabs(const String& text) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi disconnected! Cannot request speech.");
    updateWifiStatus("DISCONNECTED");
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(5); // 5-second socket timeout

  const char* host = "api.elevenlabs.io";
  const int port = 443;

  Serial.println("Connecting to ElevenLabs API...");
  if (!client.connect(host, port)) {
    Serial.println("HTTPS Connection failed!");
    return;
  }

  // Clean raw text input
  String cleanText = text;
  cleanText.replace("\"", "'");
  cleanText.replace("\r", " ");
  cleanText.replace("\n", " ");

  // Payload using eleven_v3 (Enables Audio Tags like [excited], [whispers], [gasp])
  String url = "/v1/text-to-speech/" + String(ELEVENLABS_VOICE_ID) + "/stream?output_format=mp3_44100_128";
  String payload = "{\"text\":\"" + cleanText + "\",\"model_id\":\"eleven_v3\"}";

  client.printf("POST %s HTTP/1.1\r\n", url.c_str());
  client.printf("Host: %s\r\n", host);
  client.printf("xi-api-key: %s\r\n", ELEVENLABS_API_KEY);
  client.printf("Content-Type: application/json\r\n");
  client.printf("Accept: audio/mpeg\r\n");
  client.printf("Content-Length: %d\r\n", payload.length());
  client.printf("Connection: close\r\n\r\n");
  client.print(payload);

  // Read response status with 5s timeout safeguard
  unsigned long timeoutStart = millis();
  String statusLine = "";
  while (client.connected() && statusLine.length() == 0) {
    if (millis() - timeoutStart > 5000) {
      Serial.println("Timeout waiting for ElevenLabs HTTP response!");
      client.stop();
      return;
    }
    if (client.available()) {
      statusLine = client.readStringUntil('\n');
      statusLine.trim();
    }
  }

  // Skip HTTP headers
  while (client.connected()) {
    if (client.available()) {
      String line = client.readStringUntil('\n');
      line.trim();
      if (line.length() == 0) break;
    }
  }

  if (statusLine.indexOf("200") == -1) {
    Serial.println("ElevenLabs API Error: " + statusLine);
    client.stop();
    return;
  }

  Serial.println("Streaming audio to speaker...");

  if (decoder) {
    lipSyncActive = true;

    decoder->begin();
    uint8_t buffer[512];
    size_t totalBytes = 0;
    unsigned long lastDataTime = millis();

    while (client.connected() || client.available()) {
      int bytesRead = client.read(buffer, sizeof(buffer));
      if (bytesRead > 0) {
        decoder->write(buffer, bytesRead);
        totalBytes += bytesRead;
        lastDataTime = millis(); // Reset inactivity timer
      } else {
        if (millis() - lastDataTime > 3000) {
          Serial.println("Audio stream stalled. Closing socket connection.");
          break;
        }
      }
      delay(1);
    }
    // 2. Stream Complete -> Disable Lip Sync & Turn OFF Eyes
    lipSyncActive = false;
    closeMouth();
    delay(100);
    stopMouth();

    Serial.printf("Speech playback complete (%u bytes decoded)!\n", totalBytes);
  }

  client.stop();
}

void openMouth() {
  digitalWrite(MOUTH_IN1, HIGH);
  digitalWrite(MOUTH_IN2, LOW);
  mouthIsOpen = true;
}

void closeMouth() {
  digitalWrite(MOUTH_IN1, LOW);
  digitalWrite(MOUTH_IN2, HIGH);
  mouthIsOpen = false;
}

void stopMouth() {
  digitalWrite(MOUTH_IN1, LOW);
  digitalWrite(MOUTH_IN2, LOW);
  mouthIsOpen = false;
}
