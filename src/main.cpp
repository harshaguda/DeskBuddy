#include "display.h"
#include "ui.h"
#include <Arduino.h>
#include <SensirionI2cSht4x.h>
#include <Wire.h>
#include <WiFi.h>
#include <time.h>
#include <ArduinoJson.h>
#include <math.h>

// Generated at build time from secrets.env (see tools/gen_secrets.py)
#include "secrets.h"

// Set to 1 to enable Spotify
#define ENABLE_SPOTIFY 1
#define SPOTIFY_DEBUG 1

// 0-255 (0 = off, 255 = full brightness)
#define DISPLAY_BRIGHTNESS_DAY 200
#define DISPLAY_BRIGHTNESS_NIGHT 10

#if ENABLE_SPOTIFY
#include <WiFiClientSecure.h>
#endif

const char* WIFI_SSID = SECRET_WIFI_SSID;
const char* WIFI_PASSWORD = SECRET_WIFI_PASSWORD;

#if ENABLE_SPOTIFY
const char* CLIENT_ID = SECRET_SPOTIFY_CLIENT_ID;
const char* CLIENT_SECRET = SECRET_SPOTIFY_CLIENT_SECRET;
const char* REFRESH_TOKEN = SECRET_SPOTIFY_REFRESH_TOKEN; // Only needed for Now Playing mode

// Spotify endpoints
const char* TOKEN_HOST = "accounts.spotify.com";
const char* API_HOST = "api.spotify.com";

// Access token cache
char accessToken[512] = {0};
bool hasAccessToken = false;
unsigned long tokenExpiresAtMs = 0; // millis() deadline

// Precomputed base64 for CLIENT_ID:CLIENT_SECRET
const char* SPOTIFY_BASIC_AUTH_B64 = SECRET_SPOTIFY_BASIC_AUTH_B64;

// Response buffer size (kept modest to reduce memory and flash usage)
static const size_t SPOTIFY_BODY_BUFFER = 8192;
static char spotifyBody[SPOTIFY_BODY_BUFFER];
static long spotifyLastContentLength = -1;
static bool spotifyBodyTruncated = false;
#endif

// --- Utility helpers ---
#if ENABLE_SPOTIFY
size_t readHttpBody(WiFiClientSecure& client, char* out, size_t outSize) {
    if (outSize == 0) return 0;
    out[0] = '\0';

    long contentLength = -1;
    spotifyBodyTruncated = false;
    bool headersDone = false;
    char line[128];
    size_t lineIdx = 0;

    // Read headers line-by-line to find Content-Length
    while (client.connected() && !headersDone) {
        int c = client.read();
        if (c < 0) continue;

        if (c == '\n') {
            line[lineIdx] = '\0';
            // Strip CR
            if (lineIdx > 0 && line[lineIdx - 1] == '\r') line[lineIdx - 1] = '\0';

            if (line[0] == '\0') {
                headersDone = true;
                break;
            }

            if (strncasecmp(line, "Content-Length:", 15) == 0) {
                contentLength = atol(line + 15);
            }

            lineIdx = 0;
        } else {
            if (lineIdx + 1 < sizeof(line)) {
                line[lineIdx++] = (char)c;
            }
        }
    }

    spotifyLastContentLength = contentLength;
    size_t idx = 0;
    unsigned long lastByteAt = millis();
    if (contentLength >= 0) {
        long remaining = contentLength;
        while (client.connected() && remaining > 0) {
            int c = client.read();
            if (c < 0) {
                if (millis() - lastByteAt > 2000) break;
                delay(1);
                continue;
            }
            lastByteAt = millis();
            if (idx + 1 < outSize) {
                out[idx++] = (char)c;
            } else {
                spotifyBodyTruncated = true;
            }
            remaining--;
        }
        // Drain remaining bytes if truncated
        while (client.connected() && remaining > 0) {
            int c = client.read();
            if (c < 0) break;
            remaining--;
        }
    } else {
        while (client.connected()) {
            int c = client.read();
            if (c < 0) {
                if (millis() - lastByteAt > 2000) break;
                delay(1);
                continue;
            }
            lastByteAt = millis();
            if (idx + 1 < outSize) {
                out[idx++] = (char)c;
            } else {
                spotifyBodyTruncated = true;
            }
        }
    }
    out[idx] = '\0';
    return idx;
}

bool jsonFindString(const char* json, const char* key, char* out, size_t outSize) {
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return false;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    if (*p != '"') return false;
    p++;
    const char* end = strchr(p, '"');
    if (!end) return false;
    size_t len = (size_t)(end - p);
    if (len >= outSize) len = outSize - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return true;
}

bool jsonFindInt(const char* json, const char* key, long& valueOut) {
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return false;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return false;
    p++;
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    if (!isDigit(*p)) return false;
    valueOut = atol(p);
    return true;
}

const char* jsonFindObjectStart(const char* json, const char* key) {
    char pattern[32];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char* p = strstr(json, pattern);
    if (!p) return nullptr;
    p = strchr(p + strlen(pattern), ':');
    if (!p) return nullptr;
    p++;
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    return (*p == '{') ? p : nullptr;
}

bool refreshAccessToken() {
    WiFiClientSecure client;
    client.setInsecure(); // For simplicity; consider pinning Spotify certs in production

#if SPOTIFY_DEBUG
    Serial.println(F("Spotify: refreshing access token"));
#endif

    if (!client.connect(TOKEN_HOST, 443)) {
        Serial.println("Failed to connect to token host");
        return false;
    }

    char body[256];
    snprintf(body, sizeof(body), "grant_type=refresh_token&refresh_token=%s", REFRESH_TOKEN);

    client.print(F("POST /api/token HTTP/1.1\r\n"));
    client.print(F("Host: "));
    client.print(TOKEN_HOST);
    client.print(F("\r\nAuthorization: Basic "));
    client.print(SPOTIFY_BASIC_AUTH_B64);
    client.print(F("\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: "));
    client.print(strlen(body));
    client.print(F("\r\nConnection: close\r\n\r\n"));
    client.print(body);

    readHttpBody(client, spotifyBody, sizeof(spotifyBody));

#if SPOTIFY_DEBUG
    Serial.print(F("Spotify: token response bytes="));
    Serial.println(strlen(spotifyBody));
#endif

    long expiresIn = 3600;
    if (!jsonFindString(spotifyBody, "access_token", accessToken, sizeof(accessToken))) {
#if SPOTIFY_DEBUG
        Serial.println("Failed to parse access_token");
        Serial.println(spotifyBody);
#endif
        return false;
    }
    jsonFindInt(spotifyBody, "expires_in", expiresIn);

    hasAccessToken = true;
    tokenExpiresAtMs = millis() + (unsigned long)expiresIn * 1000UL;
    return true;
}

bool ensureAccessToken() {
    if (!hasAccessToken || millis() > tokenExpiresAtMs - 60000UL) {
        return refreshAccessToken();
    }
    return true;
}

bool httpGet(const char* host, const char* path, const char* bearerToken, int& httpStatus, char* bodyOut, size_t bodyOutSize) {
    WiFiClientSecure client;
    client.setInsecure();

    if (!client.connect(host, 443)) {
        Serial.println("Failed to connect to API host");
        httpStatus = -1;
        if (bodyOutSize > 0) bodyOut[0] = '\0';
        return false;
    }

    client.print(F("GET "));
    client.print(path);
    client.print(F(" HTTP/1.1\r\nHost: "));
    client.print(host);
    client.print(F("\r\nAuthorization: Bearer "));
    client.print(bearerToken);
    client.print(F("\r\nConnection: close\r\n\r\n"));

    // Read status line (no String usage)
    char statusLine[64];
    size_t sidx = 0;
    while (client.connected()) {
        int c = client.read();
        if (c < 0) continue;
        if (c == '\n' || sidx + 1 >= sizeof(statusLine)) break;
        statusLine[sidx++] = (char)c;
    }
    statusLine[sidx] = '\0';
    httpStatus = 0;
    if (strncmp(statusLine, "HTTP/", 5) == 0) {
        const char* p = strchr(statusLine, ' ');
        if (p) httpStatus = atoi(p + 1);
    }

#if SPOTIFY_DEBUG
    Serial.print(F("Spotify: HTTP status="));
    Serial.println(httpStatus);
#endif

    readHttpBody(client, bodyOut, bodyOutSize);

#if SPOTIFY_DEBUG
    Serial.print(F("Spotify: body bytes="));
    Serial.println(strlen(bodyOut));
    Serial.print(F("Spotify: content-length="));
    Serial.println(spotifyLastContentLength);
    Serial.print(F("Spotify: truncated="));
    Serial.println(spotifyBodyTruncated ? "yes" : "no");
#endif
    return true;
}

bool extractTrackInfo(const char* body, char* trackOut, size_t trackSize, char* artistOut, size_t artistSize, long& durationMs, long& progressMs) {
    if (!body || body[0] == '\0') return false;

    StaticJsonDocument<128> filter;
    filter["item"]["name"] = true;
    filter["item"]["duration_ms"] = true;
    filter["item"]["artists"][0]["name"] = true;
    filter["progress_ms"] = true;

    StaticJsonDocument<768> doc;
    DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (err) {
#if SPOTIFY_DEBUG
        Serial.print(F("Spotify: JSON error="));
        Serial.println(err.c_str());
#endif
        return false;
    }

    const char* name = doc["item"]["name"];
    const char* artist = doc["item"]["artists"][0]["name"];
    durationMs = doc["item"]["duration_ms"] | 0L;
    progressMs = doc["progress_ms"] | 0L;

    if (!name || !artist) {
#if SPOTIFY_DEBUG
        Serial.println(F("Spotify: missing track/artist in JSON"));
#endif
        return false;
    }

    strncpy(trackOut, name, trackSize - 1);
    trackOut[trackSize - 1] = '\0';
    strncpy(artistOut, artist, artistSize - 1);
    artistOut[artistSize - 1] = '\0';
    return true;
}
#endif

void connectWiFi() {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("Connecting to WiFi");
    int i = 0;
    while (WiFi.status() != WL_CONNECTED) {
        delay(500);
        if (i >= 10){
            ESP.restart();
        }
        i += 1;
        Serial.print(".");
    }
    Serial.println("\nWiFi connected");
    Serial.print("ESP32 IP: ");
    Serial.println(WiFi.localIP());
}

#ifdef NO_ERROR
#undef NO_ERROR
#endif
#define NO_ERROR 0

SensirionI2cSht4x sensor;

static int16_t error;
Display screen;
static int lastPrintedMinute = -1;
static int currentBrightness = -1;
static int currentThemeMode = -1; // -1 unknown, 0 light, 1 dark
static bool envSmoothInit = false;
static float tempSmooth = 0.0f;
static float humSmooth = 0.0f;
static float lastTempDisplayed = 10000.0f;
static float lastHumDisplayed = 10000.0f;
static const float ENV_SMOOTH_ALPHA = 0.2f; // lower = smoother

const char* TZ_INFO = "CET-1CEST,M3.5.0/02,M10.5.0/03"; // Central Europe with DST
const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.nist.gov";

static void formatMsToMinSec(long ms, char* out, size_t outSize) {
    if (!out || outSize == 0) return;
    if (ms < 0) ms = 0;
    long totalSeconds = ms / 1000L;
    long minutes = totalSeconds / 60L;
    long seconds = totalSeconds % 60L;
    snprintf(out, outSize, "%02ld:%02ld", minutes, seconds);
}

void updateTimeOfDay() {
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo)) {
        return;
    }

    int desiredBrightness = (timeinfo.tm_hour >= 23 || timeinfo.tm_hour < 8)
                                 ? DISPLAY_BRIGHTNESS_NIGHT
                                 : DISPLAY_BRIGHTNESS_DAY;
    if (desiredBrightness != currentBrightness) {
        currentBrightness = desiredBrightness;
        screen.setBrightness(currentBrightness);
    }

    int desiredThemeMode = (timeinfo.tm_hour >= 23 || timeinfo.tm_hour < 8) ? 1 : 0;
    if (desiredThemeMode != currentThemeMode) {
        currentThemeMode = desiredThemeMode;
        lv_disp_t *dispp = lv_disp_get_default();
        if (dispp) {
            lv_theme_t *theme = lv_theme_default_init(dispp,
                                                     lv_palette_main(LV_PALETTE_BLUE),
                                                     lv_palette_main(LV_PALETTE_RED),
                                                     currentThemeMode == 1,
                                                     LV_FONT_DEFAULT);
            lv_disp_set_theme(dispp, theme);
        }
    }

    if (timeinfo.tm_min != lastPrintedMinute) {
        lastPrintedMinute = timeinfo.tm_min;
        char timeHourBuf[3];
        char timeMinuteBuf[3];
        snprintf(timeHourBuf, sizeof(timeHourBuf), "%02d", timeinfo.tm_hour);
        snprintf(timeMinuteBuf, sizeof(timeMinuteBuf), "%02d", timeinfo.tm_min);
        lv_label_set_text(ui_timeHour, timeHourBuf);
        lv_label_set_text(ui_timeMinute, timeMinuteBuf);
    }
}

void setup()
{
    /* prepare for possible serial debug */
    Serial.begin( 115200 );
    Wire.begin(16, 15);
    sensor.begin(Wire, SHT40_I2C_ADDR_44);

    sensor.softReset();
    delay(10);
    uint32_t serialNumber = 0;
    error = sensor.serialNumber(serialNumber);
    if (error != NO_ERROR) {
        return;
    }
    /*** Init screen ***/
    screen.init();
    screen.setBrightness(DISPLAY_BRIGHTNESS_DAY);
    ui_init();
    connectWiFi();
    configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2);

#if SPOTIFY_DEBUG
    Serial.println(F("Spotify: debug enabled"));
#endif

#if !ENABLE_SPOTIFY
    lv_label_set_text(ui_NowPlayingTrack, "Spotify disabled");
    lv_label_set_text(ui_NowPlayingArtist, "");
#endif
}

void loop()
{   
    float aTemperature = 0.0;
    float aHumidity = 0.0;
    error = sensor.measureLowestPrecision(aTemperature, aHumidity);
    if (error != NO_ERROR) {
        return;
    }
    screen.routine(); /* let the GUI do its work */
    delay( 25 );

    updateTimeOfDay();

    if (!envSmoothInit) {
        tempSmooth = aTemperature;
        humSmooth = aHumidity;
        envSmoothInit = true;
    } else {
        tempSmooth = (ENV_SMOOTH_ALPHA * aTemperature) + ((1.0f - ENV_SMOOTH_ALPHA) * tempSmooth);
        humSmooth = (ENV_SMOOTH_ALPHA * aHumidity) + ((1.0f - ENV_SMOOTH_ALPHA) * humSmooth);
    }

    float tempRounded = roundf(tempSmooth * 10.0f) / 10.0f;
    float humRounded = roundf(humSmooth * 10.0f) / 10.0f;

    if (tempRounded != lastTempDisplayed) {
        char tempBuf[8];
        dtostrf(tempRounded, 0, 1, tempBuf);
        lv_label_set_text(ui_Label1, tempBuf);
        lv_arc_set_value(ui_Arc1, (int)roundf(tempSmooth));
        lastTempDisplayed = tempRounded;
    }

    if (humRounded != lastHumDisplayed) {
        char humBuf[8];
        dtostrf(humRounded, 0, 1, humBuf);
        lv_label_set_text(ui_textHumidity, humBuf);
        lv_arc_set_value(ui_ArcHumidity, (int)roundf(humSmooth));
        lastHumDisplayed = humRounded;
    }

#if ENABLE_SPOTIFY
    if (!ensureAccessToken()) {
        Serial.println("Token refresh failed");
        delay(5000);
        return;
    }

    int status = 0;
    if (!httpGet(API_HOST, "/v1/me/player/currently-playing?fields=item(name,duration_ms,artists(name)),progress_ms", accessToken, status, spotifyBody, sizeof(spotifyBody))) {
        delay(5000);
        return;
    }

    if (status == 204) {
#if SPOTIFY_DEBUG
        Serial.println(F("Spotify: no track currently playing"));
#endif
    } else if (status >= 200 && status < 300) {
        char track[128];
        char artist[128];
        long durationMs = 0;
        long progressMs = 0;
        if (extractTrackInfo(spotifyBody, track, sizeof(track), artist, sizeof(artist), durationMs, progressMs)) {
            float tracker = (durationMs > 0) ? (float(progressMs) / float(durationMs)) : 0.0f;
#if SPOTIFY_DEBUG
            Serial.print("Now Playing: ");
            Serial.print(track);
            Serial.print(" — ");
            Serial.println(artist);
#endif
            lv_label_set_text(ui_NowPlayingTrack, track);
            lv_label_set_text(ui_NowPlayingArtist, artist);
            lv_bar_set_value(ui_SpotifyProgess, int(tracker * 100), LV_ANIM_ON);

            char progressBuf[8];
            char durationBuf[8];
            formatMsToMinSec(progressMs, progressBuf, sizeof(progressBuf));
            formatMsToMinSec(durationMs, durationBuf, sizeof(durationBuf));
            lv_label_set_text(ui_progress, progressBuf);
            lv_label_set_text(ui_duration, durationBuf);
        }
    } else {
#if SPOTIFY_DEBUG
        Serial.print("HTTP error: ");
        Serial.println(status);
        Serial.println(spotifyBody);
#endif
    }
#endif
    delay(500);
}