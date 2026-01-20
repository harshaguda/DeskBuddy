#include "wifi_helper.h"
#include <Arduino.h>
#include <WiFi.h>

// Generated at build time from secrets.env (see tools/gen_secrets.py)
#include "secrets.h"

static const char* WIFI_SSID = SECRET_WIFI_SSID;
static const char* WIFI_PASSWORD = SECRET_WIFI_PASSWORD;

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
