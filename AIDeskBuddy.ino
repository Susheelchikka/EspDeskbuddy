#include <WiFiManager.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <AudioTools.h>
#include "secrets.h"
#include <math.h>

// ---------------- PIN MAPPING ----------------
#define BUTTON_PIN   0
#define I2S_MIC_WS   15
#define I2S_MIC_SD   13
#define I2S_MIC_SCK  2

#define I2S_SPK_LRC  25
#define I2S_SPK_BCLK 26
#define I2S_SPK_DIN  22

// ---------------- SETTINGS ----------------
#define SAMPLE_RATE 16000
#define RECORD_TIME 3
#define WAV_HEADER_SIZE 44
#define AUDIO_BUFFER_SIZE (SAMPLE_RATE * RECORD_TIME * 2)

// ---------------- GLOBALS ----------------
I2SStream i2s_mic;
uint8_t* wav_buffer = nullptr;
size_t recorded_bytes = 0;

enum AssistantState { STATE_IDLE, STATE_LISTENING };
AssistantState currentState = STATE_IDLE;

void playTTS(String text);

// ------------------------------------------------
// WAV HEADER (VALID FORMAT)
// ------------------------------------------------
void writeWavHeader(uint8_t* header, uint32_t dataSize) {

  uint32_t fileSize = dataSize + 36;
  uint32_t byteRate = SAMPLE_RATE * 2;

  memcpy(header, "RIFF", 4);
  header[4] = fileSize & 0xff;
  header[5] = (fileSize >> 8) & 0xff;
  header[6] = (fileSize >> 16) & 0xff;
  header[7] = (fileSize >> 24) & 0xff;

  memcpy(header + 8, "WAVE", 4);
  memcpy(header + 12, "fmt ", 4);

  header[16] = 16; header[17]=0; header[18]=0; header[19]=0;
  header[20] = 1;  header[21]=0;
  header[22] = 1;  header[23]=0;

  header[24] = SAMPLE_RATE & 0xff;
  header[25] = (SAMPLE_RATE >> 8) & 0xff;
  header[26] = (SAMPLE_RATE >> 16) & 0xff;
  header[27] = (SAMPLE_RATE >> 24) & 0xff;

  header[28] = byteRate & 0xff;
  header[29] = (byteRate >> 8) & 0xff;
  header[30] = (byteRate >> 16) & 0xff;
  header[31] = (byteRate >> 24) & 0xff;

  header[32] = 2; header[33]=0;
  header[34] = 16; header[35]=0;

  memcpy(header + 36, "data", 4);

  header[40] = dataSize & 0xff;
  header[41] = (dataSize >> 8) & 0xff;
  header[42] = (dataSize >> 16) & 0xff;
  header[43] = (dataSize >> 24) & 0xff;
}

// ------------------------------------------------
// SPEAKER TEST TONE
// ------------------------------------------------
void testSpeaker() {

  Serial.println("Testing speaker...");

  I2SStream i2s_spk;
  auto config = i2s_spk.defaultConfig(TX_MODE);

  config.pin_ws = I2S_SPK_LRC;
  config.pin_bck = I2S_SPK_BCLK;
  config.pin_data = I2S_SPK_DIN;

  config.sample_rate = SAMPLE_RATE;
  config.channels = 1;
  config.bits_per_sample = 16;
  config.port_no = 1;

  i2s_spk.begin(config);

  int16_t sample;
  for (int i = 0; i < SAMPLE_RATE; i++) {
    sample = 10000 * sin(2 * PI * 440 * i / SAMPLE_RATE);
    i2s_spk.write((uint8_t*)&sample, 2);
  }

  i2s_spk.end();
}

// ------------------------------------------------
// SETUP
// ------------------------------------------------
void setup() {

  Serial.begin(115200);
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  WiFiManager wifiManager;
  wifiManager.autoConnect("AI_Desk_Buddy");

  Serial.println("System Ready!");

  testSpeaker();   // 🔥 ensures speaker works
}

// ------------------------------------------------
// RECORD AUDIO
// ------------------------------------------------
void recordAudio() {

  if (wav_buffer) free(wav_buffer);

  wav_buffer = (uint8_t*)malloc(WAV_HEADER_SIZE + AUDIO_BUFFER_SIZE);
  if (!wav_buffer) return;

  auto config = i2s_mic.defaultConfig(RX_MODE);
  config.pin_ws = I2S_MIC_WS;
  config.pin_bck = I2S_MIC_SCK;
  config.pin_data = I2S_MIC_SD;
  config.sample_rate = SAMPLE_RATE;
  config.bits_per_sample = 32;
  config.channels = 1;
  config.port_no = 0;

  i2s_mic.begin(config);

  Serial.println("🎙️ Listening...");

  recorded_bytes = 0;
  unsigned long start = millis();

  int32_t sample32;
  int16_t sample16;

  while (millis() - start < RECORD_TIME * 1000) {

    if (recorded_bytes >= AUDIO_BUFFER_SIZE) break;

    if (i2s_mic.readBytes((uint8_t*)&sample32, 4) == 4) {

      sample16 = sample32 >> 11;
      memcpy(wav_buffer + WAV_HEADER_SIZE + recorded_bytes, &sample16, 2);
      recorded_bytes += 2;
    }
  }

  i2s_mic.end();

  Serial.print("Recorded bytes: ");
  Serial.println(recorded_bytes);

  writeWavHeader(wav_buffer, recorded_bytes);
}

// ------------------------------------------------
// SEND TO GROQ STT
// ------------------------------------------------
String sendAudioToSTT() {

  Serial.println("Transcribing...");

  WiFiClientSecure client;
  client.setInsecure();

  if (!client.connect("api.groq.com", 443)) return "";

  String boundary = "----ESP32";

  String bodyStart =
      "--" + boundary + "\r\n"
      "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
      "whisper-large-v3\r\n"
      "--" + boundary + "\r\n"
      "Content-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\n"
      "Content-Type: audio/wav\r\n\r\n";

  String bodyEnd = "\r\n--" + boundary + "--\r\n";

  size_t totalLen = bodyStart.length() + WAV_HEADER_SIZE + recorded_bytes + bodyEnd.length();

  client.println("POST /openai/v1/audio/transcriptions HTTP/1.1");
  client.println("Host: api.groq.com");
  client.println("Authorization: Bearer " + String(GROQ_API_KEY));
  client.println("Content-Type: multipart/form-data; boundary=" + boundary);
  client.println("Content-Length: " + String(totalLen));
  client.println();
  client.print(bodyStart);
  client.write(wav_buffer, WAV_HEADER_SIZE + recorded_bytes);
  client.print(bodyEnd);

  while (client.connected()) {
    if (client.readStringUntil('\n') == "\r") break;
  }

  String response = client.readString();
  client.stop();

  Serial.println("---- STT RESPONSE ----");
  Serial.println(response);

  JsonDocument doc;
  deserializeJson(doc, response);

  if (!doc["text"].isNull())
    return doc["text"].as<String>();

  return "";
}

// ------------------------------------------------
// SEND TO LLM
// ------------------------------------------------
String sendTextToLLM(String text) {

  Serial.println("Thinking...");

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.begin(client, "https://api.groq.com/openai/v1/chat/completions");
  http.addHeader("Authorization", "Bearer " + String(GROQ_API_KEY));
  http.addHeader("Content-Type", "application/json");

  JsonDocument doc;
  doc["model"] = "llama-3.1-8b-instant";
  doc["max_tokens"] = 40;

  JsonArray messages = doc["messages"].to<JsonArray>();
  JsonObject msg = messages.add<JsonObject>();
  msg["role"] = "user";
  msg["content"] = text;

  String payload;
  serializeJson(doc, payload);

  int code = http.POST(payload);
  if (code != 200) return "";

  String response = http.getString();
  http.end();

  JsonDocument resDoc;
  deserializeJson(resDoc, response);

  return resDoc["choices"][0]["message"]["content"].as<String>();
}

// ------------------------------------------------
// ELEVENLABS TTS
// ------------------------------------------------
void playTTS(String text) {

  Serial.println("Starting TTS...");

  JsonDocument doc;
  doc["text"] = text;
  doc["model_id"] = "eleven_multilingual_v2";

  String body;
  serializeJson(doc, body);

  WiFiClientSecure client;
  client.setInsecure();

  if (!client.connect("api.elevenlabs.io", 443)) return;

  client.println("POST /v1/text-to-speech/" + String(ELEVENLABS_VOICE_ID) + "?output_format=wav_16000 HTTP/1.1");
  client.println("Host: api.elevenlabs.io");
  client.println("xi-api-key: " + String(ELEVENLABS_API_KEY));
  client.println("Content-Type: application/json");
  client.println("Accept: audio/wav");
  client.println("Content-Length: " + String(body.length()));
  client.println("Connection: close");
  client.println();
  client.print(body);

  while (client.connected()) {
    if (client.readStringUntil('\n') == "\r") break;
  }

  while (!client.available()) delay(1);

  I2SStream i2s_spk;
  auto config = i2s_spk.defaultConfig(TX_MODE);
  config.pin_ws = I2S_SPK_LRC;
  config.pin_bck = I2S_SPK_BCLK;
  config.pin_data = I2S_SPK_DIN;
  config.sample_rate = SAMPLE_RATE;
  config.channels = 1;
  config.bits_per_sample = 16;
  config.port_no = 1;

  i2s_spk.begin(config);

  uint8_t header[44];
  client.read(header, 44);

  uint8_t buffer[512];
  while (client.connected() || client.available()) {
    int len = client.read(buffer, 512);
    if (len > 0) i2s_spk.write(buffer, len);
  }

  i2s_spk.end();
  client.stop();
}

// ------------------------------------------------
// LOOP
// ------------------------------------------------
void loop() {

  if (currentState == STATE_IDLE && digitalRead(BUTTON_PIN) == LOW) {
    delay(200);
    currentState = STATE_LISTENING;
  }

  if (currentState == STATE_LISTENING) {

    recordAudio();
    String userText = sendAudioToSTT();

    if (userText.length() > 1) {

      Serial.println("You: " + userText);
      String aiResponse = sendTextToLLM(userText);

      if (aiResponse.length() > 1) {
        Serial.println("AI: " + aiResponse);
        playTTS(aiResponse);   // 🔥 SOUND OUTPUT
      }
    }

    currentState = STATE_IDLE;
    Serial.println("Ready.");
  }
}