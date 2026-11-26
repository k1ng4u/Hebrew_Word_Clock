#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <LittleFS.h>
#include <GxEPD2_BW.h>
#include <esp_sleep.h>

// ==============================================================
// Configuration
// ==============================================================
const char* ntpServer = "pool.ntp.org";
const char* tzInfo = "IST-2IDT,M3.4.4/26,M10.5.0";

// Open-Meteo API for Kiryat Gat (31.61, 34.76)
const char* weatherUrl = "https://api.open-meteo.com/v1/forecast?latitude=31.61&longitude=34.76&daily=apparent_temperature_max,apparent_temperature_min,precipitation_sum,precipitation_probability_max&timezone=Asia%2FJerusalem&forecast_days=1";

// Re-sync NTP and weather every 180 wakeups (~3 hours)
const int SYNC_INTERVAL_WAKEUPS = 180;

// Set to true to show the clothing tip only between 06:00 and 10:00
const bool SHOW_TIP_ONLY_MORNING = true;

// ==============================================================
// RTC Memory (Persists across Deep Sleep)
// ==============================================================
RTC_DATA_ATTR bool timeSynchronized = false;
RTC_DATA_ATTR int wakeupsSinceSync = 0;
RTC_DATA_ATTR int activeTipId = -1; // -1 = none, 0..5 = tip index

const char* TIP_FILES[] = {
    "/tip_rain.bmp",     // 0
    "/tip_heatwave.bmp", // 1
    "/tip_cold.bmp",     // 2
    "/tip_layers.bmp",   // 3
    "/tip_hot.bmp",      // 4
    "/tip_nice.bmp"      // 5
};

// E-Ink display initialization for Seeed Studio 7.5"
GxEPD2_BW<GxEPD2_750_T7, GxEPD2_750_T7::HEIGHT> display(
    GxEPD2_750_T7(/*CS=*/ D1, /*DC=*/ D3, /*RST=*/ D0, /*BUSY=*/ D2)
);

// ==============================================================
// Network: Credentials, NTP & Weather Sync
// ==============================================================
bool loadWifiCredentials(String &outSsid, String &outPassword) {
    File file = LittleFS.open("/wifi.json", "r");
    if (!file) {
        Serial.println("[WIFI] Failed to open /wifi.json");
        return false;
    }

    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, file);
    file.close();

    if (error) {
        Serial.printf("[WIFI] Failed to parse /wifi.json: %s\n", error.c_str());
        return false;
    }

    outSsid = doc["ssid"] | "";
    outPassword = doc["password"] | "";

    if (outSsid.isEmpty()) {
        Serial.println("[WIFI] SSID is missing in /wifi.json");
        return false;
    }
    return true;
}

void fetchWeatherTip() {
    WiFiClientSecure client;
    client.setInsecure(); // Skip certificate validation for lightweight ESP32 requests

    HTTPClient http;
    http.setTimeout(5000);

    if (!http.begin(client, weatherUrl)) {
        Serial.println("[WEATHER] HTTP begin failed.");
        return;
    }

    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
        String payload = http.getString();
        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, payload);

        if (!error) {
            float tempMax = doc["daily"]["apparent_temperature_max"][0] | 22.0f;
            float tempMin = doc["daily"]["apparent_temperature_min"][0] | 15.0f;
            float precipSum = doc["daily"]["precipitation_sum"][0] | 0.0f;
            int precipProb = doc["daily"]["precipitation_probability_max"][0] | 0;

            Serial.printf("[WEATHER] Max: %.1fC, Min: %.1fC, Rain: %.1fmm (%d%%)\n",
                          tempMax, tempMin, precipSum, precipProb);

            // Priority-based decision tree
            if (precipProb >= 45 && precipSum >= 1.0f) {
                activeTipId = 0; // tip_rain
            } else if (tempMax >= 33.0f) {
                activeTipId = 1; // tip_heatwave
            } else if (tempMax <= 17.0f) {
                activeTipId = 2; // tip_cold
            } else if (tempMin <= 15.0f && (tempMax - tempMin) >= 9.0f) {
                activeTipId = 3; // tip_layers
            } else if (tempMax >= 26.0f) {
                activeTipId = 4; // tip_hot
            } else {
                activeTipId = 5; // tip_nice
            }
            Serial.printf("[WEATHER] Selected Tip ID: %d\n", activeTipId);
        } else {
            Serial.printf("[WEATHER] JSON parse error: %s\n", error.c_str());
        }
    } else {
        Serial.printf("[WEATHER] HTTP GET failed, code: %d\n", httpCode);
    }

    http.end();
}

void syncTimeAndWeather() {
    String wifiSsid, wifiPassword;
    if (!loadWifiCredentials(wifiSsid, wifiPassword)) {
        Serial.println("[WIFI] Aborting sync due to missing credentials.");
        return;
    }

    Serial.println("[WIFI] Attempting to connect to WiFi...");
    WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());

    int retries = 0;
    while (WiFi.status() != WL_CONNECTED && retries < 20) {
        delay(500);
        Serial.print(".");
        retries++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("\n[WIFI] Connected successfully!");

        configTzTime(tzInfo, ntpServer);

        struct tm timeinfo;
        int retry = 0;
        while (!getLocalTime(&timeinfo, 1000) && retry < 10) {
            Serial.print(".");
            retry++;
        }

        if (retry < 10) {
            timeSynchronized = true;
            Serial.println("\n[NTP] Time synchronized successfully!");
        }

        // Fetch weather during the same Wi-Fi session
        fetchWeatherTip();
    } else {
        Serial.println("\n[WIFI] Connection failed.");
    }

    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
}

// ==============================================================
// BMP Helpers
// ==============================================================
uint16_t read16(File& f) {
    uint16_t result;
    ((uint8_t *)&result)[0] = f.read();
    ((uint8_t *)&result)[1] = f.read();
    return result;
}

uint32_t read32(File& f) {
    uint32_t result;
    ((uint8_t *)&result)[0] = f.read();
    ((uint8_t *)&result)[1] = f.read();
    ((uint8_t *)&result)[2] = f.read();
    ((uint8_t *)&result)[3] = f.read();
    return result;
}

void getBmpDim(const char *filename, int32_t &w, int32_t &h) {
    w = 0; h = 0;
    File bmpFS = LittleFS.open(filename, "r");
    if (!bmpFS) return;
    if (read16(bmpFS) == 0x4D42) {
        read32(bmpFS);
        read32(bmpFS);
        read32(bmpFS);
        read32(bmpFS);
        w = read32(bmpFS);
        h = abs((int32_t)read32(bmpFS));
    }
    bmpFS.close();
}

void drawBmp(const char *filename, int16_t x, int16_t y) {
    File bmpFS = LittleFS.open(filename, "r");
    if (!bmpFS) return;

    if (read16(bmpFS) == 0x4D42) {
        read32(bmpFS);
        read32(bmpFS);
        uint32_t seekOffset = read32(bmpFS);
        read32(bmpFS);
        int32_t w = read32(bmpFS);
        int32_t h = abs((int32_t)read32(bmpFS));
        if (read16(bmpFS) == 1 && read16(bmpFS) == 1) {
            bmpFS.seek(seekOffset);
            uint16_t padding = (4 - ((w + 7) / 8) % 4) % 4;
            uint8_t lineBuffer[(w + 7) / 8 + padding];
            for (int32_t row = 0; row < h; row++) {
                bmpFS.read(lineBuffer, sizeof(lineBuffer));
                uint8_t *bptr = lineBuffer;
                uint8_t mask = 0x80;
                for (int32_t col = 0; col < w; col++) {
                    if (!(*bptr & mask)) {
                        display.drawPixel(x + col, y + (h - 1 - row), GxEPD_BLACK);
                    }
                    mask >>= 1;
                    if (mask == 0) {
                        mask = 0x80;
                        bptr++;
                    }
                }
            }
        }
    }
    bmpFS.close();
}

struct LineInfo {
    int startIndex;
    int wordCount;
    int totalWidth;
    int maxHeight;
};

// ==============================================================
// Main Routine
// ==============================================================
void setup() {
    Serial.begin(115200);

    // Load Israel timezone immediately on wakeup
    setenv("TZ", tzInfo, 1);
    tzset();

    // 1. Cold boot grace period for USB flashing (skip delay on timer wakeup)
    esp_sleep_wakeup_cause_t wakeup_reason = esp_sleep_get_wakeup_cause();
    if (wakeup_reason != ESP_SLEEP_WAKEUP_TIMER) {
        Serial.println("\n[SYSTEM] Cold boot or Reset detected!");
        Serial.println("[SYSTEM] Waiting 20 seconds to allow code updates...");
        delay(20000);
        Serial.println("[SYSTEM] Grace period over. Resuming boot.");
    }

    // 2. Mount filesystem & periodic sync
    if (!LittleFS.begin(true)) {
        Serial.println("[ERROR] LittleFS Mount Failed!");
        return;
    }

    if (!timeSynchronized || wakeupsSinceSync >= SYNC_INTERVAL_WAKEUPS) {
        syncTimeAndWeather();
        wakeupsSinceSync = 0;
    } else {
        wakeupsSinceSync++;
    }

    struct tm timeinfo;
    if (!getLocalTime(&timeinfo)) return;

    int h = timeinfo.tm_hour;
    int m = timeinfo.tm_min;

    int displayHour = h % 12;
    if (displayHour == 0) displayHour = 12;

    String hourKey = String(displayHour);
    String min1Key = "";
    String min2Key = "";
    String min3Key = "";

    // Hebrew grammar logic
    if (m == 0) {
        min1Key = "exactly";
    } else if (m == 15) {
        min1Key = "quarter";
    } else if (m == 30) {
        min1Key = "half";
    } else if (m == 1) {
        min1Key = "and_1_minute";
    } else if (m == 2) {
        min1Key = "and_2_minutes";
    } else {
        int tens = (m / 10) * 10;
        int units = m % 10;

        if (m >= 11 && m <= 19) {
            min1Key = "and_" + String(m);
        } else {
            if (tens > 0) {
                min1Key = "and_" + String(tens);
            }
            if (units > 0 && tens == 0) {
                min1Key = "and_" + String(units);
            } else if (units > 0 && tens > 0) {
                min2Key = "and_" + String(units);
            }
        }
        min3Key = "minutes";
    }

    String podKey = "night";
    if (h >= 5 && h < 12) podKey = "morning";
    else if (h >= 12 && h < 16) podKey = "noon";
    else if (h >= 16 && h < 20) podKey = "afternoon";
    else if (h >= 20 && h <= 23) podKey = "evening";

    String activeWords[5];
    int totalWords = 0;

    activeWords[totalWords++] = "/" + hourKey + ".bmp";
    if (min1Key != "") activeWords[totalWords++] = "/" + min1Key + ".bmp";
    if (min2Key != "") activeWords[totalWords++] = "/" + min2Key + ".bmp";
    if (min3Key != "") activeWords[totalWords++] = "/" + min3Key + ".bmp";
    activeWords[totalWords++] = "/" + podKey + ".bmp";

    int32_t wordW[5], wordH[5];
    for (int i = 0; i < totalWords; i++) {
        getBmpDim(activeWords[i].c_str(), wordW[i], wordH[i]);
    }

    // 3. Word Wrap calculation
    const int MAX_SCREEN_WIDTH = 760;
    const int WORD_SPACING = 20; // Adjusted for tight X-crop in Python
    const int LINE_SPACING = 20;
    const int TIP_GAP = 45;      // Vertical space between clock text and weather tip

    LineInfo lines[5];
    int lineCount = 0;
    int currentLineWidth = 0;
    int currentLineMaxH = 0;
    int currentStartIndex = 0;
    int currentWordCount = 0;

    for (int i = 0; i < totalWords; i++) {
        int addedWidth = wordW[i] + (currentWordCount > 0 ? WORD_SPACING : 0);

        if (currentLineWidth + addedWidth > MAX_SCREEN_WIDTH && currentWordCount > 0) {
            lines[lineCount] = {currentStartIndex, currentWordCount, currentLineWidth, currentLineMaxH};
            lineCount++;
            currentStartIndex = i;
            currentWordCount = 1;
            currentLineWidth = wordW[i];
            currentLineMaxH = wordH[i];
        } else {
            currentLineWidth += addedWidth;
            if (wordH[i] > currentLineMaxH) currentLineMaxH = wordH[i];
            currentWordCount++;
        }
    }
    if (currentWordCount > 0) {
        lines[lineCount] = {currentStartIndex, currentWordCount, currentLineWidth, currentLineMaxH};
        lineCount++;
    }

    // Determine whether to display the weather tip
    bool showTip = (activeTipId >= 0 && activeTipId <= 5);
    if (SHOW_TIP_ONLY_MORNING && (h < 6 || h >= 10)) {
        showTip = false;
    }

    int32_t tipW = 0, tipH = 0;
    if (showTip) {
        getBmpDim(TIP_FILES[activeTipId], tipW, tipH);
        if (tipW == 0 || tipH == 0) showTip = false;
    }

    // Calculate total vertical height (clock block + optional tip)
    int totalBlockHeight = 0;
    for (int i = 0; i < lineCount; i++) {
        totalBlockHeight += lines[i].maxHeight;
    }
    totalBlockHeight += (lineCount - 1) * LINE_SPACING;

    if (showTip) {
        totalBlockHeight += TIP_GAP + tipH;
    }

    int currentY = (480 - totalBlockHeight) / 2;

    // 4. Render to E-Ink (No rotation, RTL)
    display.init(115200);
    display.fillScreen(GxEPD_WHITE);
    display.firstPage();

    do {
        int tempY = currentY;

        for (int i = 0; i < lineCount; i++) {
            int lineStartX = (800 - lines[i].totalWidth) / 2;
            int currentX = lineStartX + lines[i].totalWidth;

            for (int w = 0; w < lines[i].wordCount; w++) {
                int wordIdx = lines[i].startIndex + w;
                currentX -= wordW[wordIdx];
                drawBmp(activeWords[wordIdx].c_str(), currentX, tempY);
                currentX -= WORD_SPACING;
            }
            tempY += lines[i].maxHeight + LINE_SPACING;
        }

        // Draw centered weather tip below clock text
        if (showTip) {
            tempY += (TIP_GAP - LINE_SPACING);
            int tipX = (800 - tipW) / 2;
            drawBmp(TIP_FILES[activeTipId], tipX, tempY);
        }
    } while (display.nextPage());

    display.powerOff();

    // 5. Deep sleep until the start of the next minute
    int secondsToNextMinute = 60 - timeinfo.tm_sec;
    if (secondsToNextMinute <= 0 || secondsToNextMinute > 60) {
        secondsToNextMinute = 60;
    }

    Serial.printf("[SYSTEM] Routine complete. Deep sleeping for %d seconds...\n", secondsToNextMinute);
    esp_sleep_enable_timer_wakeup(secondsToNextMinute * 1000000ULL);
    esp_deep_sleep_start();
}

void loop() {}