#include "spotify.h"
#include "ui.h"
#include <Arduino.h>
#include <ArduinoJson.h>

// Generated at build time from secrets.env (see tools/gen_secrets.py)
#include "secrets.h"

#if ENABLE_SPOTIFY
#include <WiFiClientSecure.h>
#endif

#if ENABLE_SPOTIFY
static const char* REFRESH_TOKEN = SECRET_SPOTIFY_REFRESH_TOKEN; // Only needed for Now Playing mode

// Spotify endpoints
static const char* TOKEN_HOST = "accounts.spotify.com";
static const char* API_HOST = "api.spotify.com";

// Access token cache
static char accessToken[512] = {0};
static bool hasAccessToken = false;
static unsigned long tokenExpiresAtMs = 0; // millis() deadline

// Precomputed base64 for CLIENT_ID:CLIENT_SECRET
static const char* SPOTIFY_BASIC_AUTH_B64 = SECRET_SPOTIFY_BASIC_AUTH_B64;

// Response buffer size (kept modest to reduce memory and flash usage)
static const size_t SPOTIFY_BODY_BUFFER = 8192;
static char spotifyBody[SPOTIFY_BODY_BUFFER];
static long spotifyLastContentLength = -1;
static bool spotifyBodyTruncated = false;
#endif

#if ENABLE_SPOTIFY
static size_t readHttpBody(WiFiClientSecure& client, char* out, size_t outSize) {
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

static bool jsonFindString(const char* json, const char* key, char* out, size_t outSize) {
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

static bool jsonFindInt(const char* json, const char* key, long& valueOut) {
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

static bool refreshAccessToken() {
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

static bool ensureAccessToken() {
	if (!hasAccessToken || millis() > tokenExpiresAtMs - 60000UL) {
		return refreshAccessToken();
	}
	return true;
}

static bool httpGet(const char* host, const char* path, const char* bearerToken, int& httpStatus, char* bodyOut, size_t bodyOutSize) {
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

static bool extractTrackInfo(const char* body, char* trackOut, size_t trackSize, char* artistOut, size_t artistSize, long& durationMs, long& progressMs) {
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

static void formatMsToMinSec(long ms, char* out, size_t outSize) {
	if (!out || outSize == 0) return;
	if (ms < 0) ms = 0;
	long totalSeconds = ms / 1000L;
	long minutes = totalSeconds / 60L;
	long seconds = totalSeconds % 60L;
	snprintf(out, outSize, "%02ld:%02ld", minutes, seconds);
}

void spotifySetup() {
#if SPOTIFY_DEBUG
	Serial.println(F("Spotify: debug enabled"));
#endif

#if !ENABLE_SPOTIFY
	lv_label_set_text(ui_NowPlayingTrack, "Spotify disabled");
	lv_label_set_text(ui_NowPlayingArtist, "");
#endif
}

void spotifyLoop() {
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
}
