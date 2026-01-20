#include "clock.h"
#include "ui.h"
#include <Arduino.h>
#include <time.h>

// 0-255 (0 = off, 255 = full brightness)
#define DISPLAY_BRIGHTNESS_DAY 200
#define DISPLAY_BRIGHTNESS_NIGHT 10

static int lastPrintedMinute = -1;
static int currentBrightness = -1;
static int currentThemeMode = -1; // -1 unknown, 0 light, 1 dark

static const char* TZ_INFO = "CET-1CEST,M3.5.0/02,M10.5.0/03"; // Central Europe with DST
static const char* NTP_SERVER_1 = "pool.ntp.org";
static const char* NTP_SERVER_2 = "time.nist.gov";

void initClock(Display& screen) {
	screen.setBrightness(DISPLAY_BRIGHTNESS_DAY);
	configTzTime(TZ_INFO, NTP_SERVER_1, NTP_SERVER_2);
}

void updateTimeOfDay(Display& screen) {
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
