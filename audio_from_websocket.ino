#include <WiFi.h>
#include <WebSocketsClient.h>        // arduinoWebSockets (Links2004)
#include <ArduinoJson.h>
#include <NimBLEDevice.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <time.h>
#include <driver/i2s.h>
#include <math.h>

// ==================== PIN CONFIG ====================
#define AMP_SD        33
#define I2S_BCLK_OUT  27
#define I2S_LRC_OUT   26
#define I2S_DIN_OUT   25

// ==================== NETWORK ====================
const char* WS_HOST = "assistant.florest.dev";
const uint16_t WS_PORT = 5000;
const char* WS_PATH = "/";

// ==================== AUDIO ====================
#define WAV_HEADER_MAX    1024

// ==================== VOLUME ====================
// Жёсткий потолок 10%. Всё, что выше — клампится.
static const float VOLUME_MAX = 0.10f;
static float gVolume = 0.10f;

static inline void setVolume(float v) {
    if (v < 0.0f) v = 0.0f;
    if (v > VOLUME_MAX) v = VOLUME_MAX;
    gVolume = v;
}

// ==================== DISPLAY ====================
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
#define MY_SDA 19
#define MY_SCL 18
#define OLED_ADDRESS 0x3C

// ==================== GLOBALS ====================
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
WebSocketsClient wsClient;

NimBLEServer* pServer = nullptr;
NimBLECharacteristic* pWifiChar = nullptr;
NimBLECharacteristic* pStatusChar = nullptr;
bool bleConnected = false;

bool wifiConnected = false;
bool wsConnected = false;

String wifiSsid, wifiPassword;

// ==================== WAV STREAMER STATE ====================
struct WavStreamer {
    bool active = false;
    uint8_t header[WAV_HEADER_MAX];
    size_t headerLen = 0;
    bool headerParsed = false;
    uint32_t dataRemaining = 0;
    uint32_t sampleRate = 44100;
    uint16_t channels = 2;
    uint16_t bits = 16;
};
static WavStreamer wav;

// ==================== TIME ====================
static const long TZ_OFFSET_SEC = 10800;

// ==================== I2S OUTPUT (AMP) ====================
void setupI2SOutput(uint32_t rate = 44100, uint16_t bits = 16, uint16_t ch = 2) {
    i2s_config_t cfg = {
        .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
        .sample_rate = rate,
        .bits_per_sample = (i2s_bits_per_sample_t)bits,
        .channel_format = (ch == 1) ? I2S_CHANNEL_FMT_ONLY_LEFT : I2S_CHANNEL_FMT_RIGHT_LEFT,
        .communication_format = I2S_COMM_FORMAT_STAND_I2S,
        .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
        .dma_buf_count = 8,
        .dma_buf_len = 1024,
        .use_apll = false,
        .tx_desc_auto_clear = true,
        .fixed_mclk = 0
    };
    i2s_pin_config_t pins = {
        .bck_io_num = I2S_BCLK_OUT,
        .ws_io_num = I2S_LRC_OUT,
        .data_out_num = I2S_DIN_OUT,
        .data_in_num = I2S_PIN_NO_CHANGE
    };
    i2s_driver_install(I2S_NUM_0, &cfg, 0, NULL);
    i2s_set_pin(I2S_NUM_0, &pins);
    i2s_start(I2S_NUM_0);
    pinMode(AMP_SD, OUTPUT);
    digitalWrite(AMP_SD, HIGH);
}

void stopI2SOutput() {
    i2s_stop(I2S_NUM_0);
    i2s_driver_uninstall(I2S_NUM_0);
}

// ==================== DISPLAY ====================
static void drawBigTime() {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    char hhmm[6];
    snprintf(hhmm, sizeof(hhmm), "%02d:%02d", t.tm_hour, t.tm_min);

    display.setTextSize(3);
    display.setTextColor(SSD1306_WHITE);
    int16_t x1, y1;
    uint16_t w, h;
    display.getTextBounds(hhmm, 0, 0, &x1, &y1, &w, &h);
    int16_t x = (SCREEN_WIDTH - w) / 2;
    display.setCursor(x, 0);
    display.print(hhmm);
}

static void drawStatusLine(const char* l1) {
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 26);
    display.println("florestdev");
    display.setCursor(0, 34);
    display.println(l1 ? l1 : "");
    display.drawLine(0, 44, 127, 44, SSD1306_WHITE);
    char buf[24];
    snprintf(buf, sizeof(buf), "WiFi:%s WS:%s", wifiConnected ? "OK" : "--", wsConnected ? "OK" : "--");
    display.setCursor(0, 47); display.println(buf);
    snprintf(buf, sizeof(buf), "BLE:%s V:%d%%", bleConnected ? "CONN" : "ADV", (int)(gVolume * 100));
    display.setCursor(0, 55); display.println(buf);
}

void updateDisplay(const char* l1) {
    display.clearDisplay();
    drawBigTime();
    drawStatusLine(l1);
    display.display();
}

// ==================== VOLUME-APPLIED I2S WRITE ====================
// Пишет PCM в I2S, применяя gVolume (только для 16-bit).
static size_t i2sWriteScaled(const uint8_t* data, size_t len) {
    static int16_t tmp[2048];
    size_t written = 0;

    if (wav.bits != 16) {
        // не 16-bit — пишем как есть, без масштабирования
        size_t w = 0;
        i2s_write(I2S_NUM_0, data, len, &w, portMAX_DELAY);
        return w;
    }

    while (written < len) {
        size_t chunk = min(sizeof(tmp), len - written);
        size_t samples = chunk / 2;
        memcpy(tmp, data + written, samples * 2);

        for (size_t i = 0; i < samples; i++) {
            int32_t s = (int32_t)tmp[i] * gVolume;
            if (s > 32767)  s = 32767;
            if (s < -32768) s = -32768;
            tmp[i] = (int16_t)s;
        }

        size_t w = 0;
        i2s_write(I2S_NUM_0, tmp, samples * 2, &w, portMAX_DELAY);
        written += w;
        if (w == 0) break;
    }
    return written;
}

// ==================== WAV STREAMING ====================
static bool wavBegin(uint8_t* hdr, size_t hdrLen) {
    if (hdrLen < 44 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0)
        return false;

    size_t off = 12;
    const uint8_t* pcm = nullptr;
    size_t pcmLen = 0;

    while (off + 8 <= hdrLen) {
        const char* id = (const char*)(hdr + off);
        uint32_t sz = *(uint32_t*)(hdr + off + 4);
        off += 8;
        if (memcmp(id, "fmt ", 4) == 0) {
            wav.channels   = *(uint16_t*)(hdr + off + 2);
            wav.sampleRate = *(uint32_t*)(hdr + off + 4);
            wav.bits       = *(uint16_t*)(hdr + off + 14);
        } else if (memcmp(id, "data", 4) == 0) {
            pcm = hdr + off;
            pcmLen = sz;
            break;
        }
        off += sz;
    }
    if (!pcm) return false;

    Serial.printf("[PLAY] %lu Hz, %d ch, %d bit, %u bytes, vol=%.0f%%\n",
                  wav.sampleRate, wav.channels, wav.bits, pcmLen, gVolume * 100.0f);

    stopI2SOutput();
    setupI2SOutput(wav.sampleRate, wav.bits, wav.channels);

    wav.dataRemaining = pcmLen;
    wav.headerParsed = true;
    wav.active = true;

    if (pcmLen > 0) {
        size_t firstChunk = min((size_t)pcmLen, hdrLen - (size_t)(pcm - hdr));
        if (firstChunk > 0) {
            size_t w = i2sWriteScaled(pcm, firstChunk);
            wav.dataRemaining -= w;
        }
    }
    return true;
}

static void wavWrite(const uint8_t* data, size_t len) {
    if (!wav.active || wav.dataRemaining == 0) return;
    size_t toWrite = min((size_t)len, (size_t)wav.dataRemaining);
    size_t written = i2sWriteScaled(data, toWrite);
    wav.dataRemaining -= written;
}

static void wavEnd() {
    if (!wav.active) return;
    wav.active = false;
    wav.headerParsed = false;
    wav.headerLen = 0;
    wav.dataRemaining = 0;
    stopI2SOutput();
    setupI2SOutput(44100, 16, 2);
    updateDisplay("Playback done");
}

// ==================== WEBSOCKET ====================
void onWsMessage(uint8_t* payload, size_t length) {
    if (!wav.active) return;

    if (!wav.headerParsed) {
        size_t toCopy = min(length, WAV_HEADER_MAX - wav.headerLen);
        memcpy(wav.header + wav.headerLen, payload, toCopy);
        wav.headerLen += toCopy;
        if (wav.headerLen >= 44) {
            if (!wavBegin(wav.header, wav.headerLen)) {
                Serial.println("[PLAY] WAV parse failed");
                wav.active = false;
            }
        }
    } else {
        wavWrite(payload, length);
    }
}

void onWsText(const char* text, size_t len) {
    StaticJsonDocument<512> d;
    if (deserializeJson(d, text, len)) return;

    const char* t = d["type"] | "";
    if (strcmp(t, "error") == 0) {
        updateDisplay(d["msg"] | "error");
    } else if (strcmp(t, "volume") == 0) {
        // сервер может попросить громкость, но выше 10% не пустим
        float v = d["value"] | gVolume;
        setVolume(v);
        Serial.printf("[VOL] set to %.0f%%\n", gVolume * 100.0f);
        updateDisplay("Volume set");
    } else if (strcmp(t, "start") == 0 && strcmp(d["kind"] | "", "audio") == 0) {
        wav.active = true;
        wav.headerParsed = false;
        wav.headerLen = 0;
        wav.dataRemaining = 0;
        updateDisplay("Streaming...");
    } else if (strcmp(t, "end") == 0 && wav.active) {
        wavEnd();
    }
}

void onWsEvent(WStype_t type, uint8_t* payload, size_t length) {
    switch (type) {
        case WStype_CONNECTED:
            wsConnected = true;
            Serial.println("[WS] Connected");
            updateDisplay("WS connected");
            break;
        case WStype_DISCONNECTED:
            wsConnected = false;
            Serial.println("[WS] Disconnected");
            updateDisplay("WS disconnected");
            break;
        case WStype_TEXT:
            onWsText((const char*)payload, length);
            break;
        case WStype_BIN:
            onWsMessage(payload, length);
            break;
        case WStype_ERROR:
            Serial.printf("[WS] Error code=%u\n", (unsigned)length);
            break;
        default:
            break;
    }
}

// ==================== BLE ====================
class WifiWriteCallback : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* pChar, NimBLEConnInfo& connInfo) override {
        std::string val = pChar->getValue();
        if (val.empty()) return;

        StaticJsonDocument<256> doc;
        if (deserializeJson(doc, val.c_str())) {
            Serial.println("[BLE] JSON parse error");
            return;
        }
        const char* ssid = doc["ssid"] | "";
        const char* pass = doc["password"] | "";
        if (strlen(ssid) == 0) {
            Serial.println("[BLE] Empty SSID");
            return;
        }
        wifiSsid = ssid;
        wifiPassword = pass;
        Serial.printf("[BLE] SSID: %s\n", ssid);
        updateDisplay("WiFi received");

        if (pStatusChar) {
            StaticJsonDocument<128> resp;
            resp["status"] = "connecting";
            String out; serializeJson(resp, out);
            pStatusChar->setValue(out.c_str());
            pStatusChar->notify();
        }

        WiFi.mode(WIFI_STA);
        WiFi.setHostname("Charlie-Assistant");
        WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
        unsigned long start = millis();
        while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) delay(250);

        if (WiFi.status() == WL_CONNECTED) {
            wifiConnected = true;
            Serial.printf("[WiFi] IP: %s\n", WiFi.localIP().toString().c_str());
            updateDisplay("WiFi OK");

            configTime(TZ_OFFSET_SEC, 0, "pool.ntp.org", "time.nist.gov");
            Serial.print("[NTP] Syncing");
            time_t now = time(nullptr);
            int tries = 0;
            while (now < 100000 && tries < 40) {
                delay(250);
                Serial.print(".");
                now = time(nullptr);
                tries++;
            }
            Serial.printf("\n[NTP] Time: %s", ctime(&now));

            if (pStatusChar) {
                StaticJsonDocument<128> r;
                r["status"] = "connected";
                r["ip"] = WiFi.localIP().toString();
                String o; serializeJson(r, o);
                pStatusChar->setValue(o.c_str());
                pStatusChar->notify();
            }

            wsClient.begin(WS_HOST, WS_PORT, WS_PATH);
            wsClient.onEvent(onWsEvent);
            wsClient.setReconnectInterval(3000);
            wsClient.enableHeartbeat(15000, 3000, 2);
        } else {
            Serial.println("[WiFi] Failed");
            updateDisplay("WiFi failed");
            if (pStatusChar) {
                StaticJsonDocument<128> r;
                r["status"] = "failed";
                String o; serializeJson(r, o);
                pStatusChar->setValue(o.c_str());
                pStatusChar->notify();
            }
        }
    }
};

class ServerCB : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer* s, NimBLEConnInfo& connInfo) override {
        bleConnected = true;
        Serial.println("[BLE] Client connected");
        updateDisplay("BLE connected");
    }
    void onDisconnect(NimBLEServer* s, NimBLEConnInfo& connInfo, int reason) override {
        bleConnected = false;
        Serial.println("[BLE] Client disconnected");
        s->startAdvertising();
        updateDisplay("BLE advertising");
    }
};

void setupBLE() {
    NimBLEDevice::init("Charlie-Assistant");
    pServer = NimBLEDevice::createServer();
    pServer->setCallbacks(new ServerCB());
    NimBLEService* svc = pServer->createService("12345678-1234-1234-1234-123456789abc");

    pWifiChar = svc->createCharacteristic(
        "87654321-4321-4321-4321-cba987654321",
        NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR
    );
    pWifiChar->setCallbacks(new WifiWriteCallback());

    pStatusChar = svc->createCharacteristic(
        "11111111-2222-3333-4444-555555555555",
        NIMBLE_PROPERTY::NOTIFY
    );

    svc->start();
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->addServiceUUID(svc->getUUID());
    adv->enableScanResponse(true);
    adv->setName("Charlie-Assistant");
    adv->start();
    Serial.println("[BLE] Advertising started");
    updateDisplay("BLE advertising");
}

// ==================== SETUP ====================
void setup() {
    Serial.begin(115200);
    Serial.setDebugOutput(true);
    Serial.println("\n=== Charlie Music Player (florestdev) ===");
    Serial.printf("[VOL] default %.0f%% (max %.0f%%)\n", gVolume * 100.0f, VOLUME_MAX * 100.0f);

    Wire.begin(MY_SDA, MY_SCL);
    if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS))
        Serial.println("[OLED] init failed");
    else { display.clearDisplay(); display.display(); }
    updateDisplay("Booting...");

    setVolume(0.10f);
    setupI2SOutput(44100, 16, 2);
    setupBLE();

    Serial.println("[MAIN] Ready. Waiting BLE credentials...");
}

// ==================== LOOP ====================
void loop() {
    if (wifiConnected) wsClient.loop();

    static unsigned long lastClock = 0;
    if (millis() - lastClock >= 1000) {
        lastClock = millis();
        if (!wav.active) {
            updateDisplay("Ready");
        }
    }
    delay(5);
}