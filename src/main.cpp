#include "clock.h"
#include "display.h"
#include "ui.h"
#include "wifi_helper.h"
#include <Arduino.h>
#include <SensirionI2cSht4x.h>
#include <Wire.h>
#include <math.h>

#include "apple_media_service.h"
#include "bluetooth.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "logger.h"
#include <esp_sleep.h>

#ifdef NO_ERROR
#undef NO_ERROR
#endif
#define NO_ERROR 0

SensirionI2cSht4x sensor;

static int16_t error;
Display screen;
static bool envSmoothInit = false;
static float tempSmooth = 0.0f;
static float humSmooth = 0.0f;
static float lastTempDisplayed = 10000.0f;
static float lastHumDisplayed = 10000.0f;
static const float ENV_SMOOTH_ALPHA = 0.2f; // lower = smoother

const unsigned long sleepTimeout = 1000 * 60 * 3; // 3 min
const unsigned long displayTimeout = 1000 * 30;   // 30 sec

unsigned long startTime = 0;
unsigned long lastMediaUpdateMillis = 0;
bool disableDisplay = false;
bool isConnected = false;
unsigned long initialFreeHeap = 0;
AppleMediaService::MediaInformation media_info;

TaskHandle_t handleSleepTask = NULL;

void handleSleep(void *parameter) {
  // current
  // leds + display on 150mA
  // leds + display off 80mA
  // deep sleep 1mA
  for (;;) {
    if (millis() - startTime >= sleepTimeout &&
        (media_info.mPlaybackState !=
             AppleMediaService::MediaInformation::PlaybackState::Playing ||
         !isConnected)) {
      esp_rom_printf("Going to deep sleep");
      delay(500);
      // Bluetooth::End();
      Serial.flush();
      btStop();
      esp_sleep_enable_ext0_wakeup(GPIO_NUM_0, LOW);
      esp_sleep_enable_ext1_wakeup(GPIO_SEL_35, ESP_EXT1_WAKEUP_ANY_LOW);
      esp_deep_sleep_start();
    }
    vTaskDelay(1000);
  }
}

static void formatMsToMinSec(long totalSeconds, char *out, size_t outSize) {
  if (!out || outSize == 0)
    return;
  if (totalSeconds < 0)
    totalSeconds = 0;

  long minutes = totalSeconds / 60L;
  long seconds = totalSeconds % 60L;
  esp_rom_printf("Formatting ms: %ld to %02ld:%02ld \n", totalSeconds, minutes,
                 seconds);
  snprintf(out, outSize, "%02ld:%02ld", minutes, seconds);
}

void updateProgressDisplay() {
  if (media_info.mDuration > 0) {
    float currentElapsed = media_info.mElapsedTime;
    if (media_info.mPlaybackState ==
        AppleMediaService::MediaInformation::PlaybackState::Playing) {
      currentElapsed += (millis() - lastMediaUpdateMillis) / 1000.0f *
                        media_info.mPlaybackRate;
    }

    // Clamp to duration
    if (currentElapsed > media_info.mDuration)
      currentElapsed = media_info.mDuration;

    char progressBuf[8];
    formatMsToMinSec((long)currentElapsed, progressBuf, sizeof(progressBuf));
    lv_label_set_text(ui_progress, progressBuf);

    float tracker = currentElapsed / media_info.mDuration;
    lv_bar_set_value(ui_SpotifyProgess, static_cast<int>(tracker * 100),
                     LV_ANIM_ON);
  }
}

void onDataUpdateCallback() {
  media_info = AppleMediaService::GetMediaInformation();
  esp_rom_printf("Media info updated. Artist: %s, Title: %s, State: %d",
                 media_info.mArtist.c_str(), media_info.mTitle.c_str(),
                 static_cast<int>(media_info.mPlaybackState));
  lv_label_set_text(ui_NowPlayingTrack, media_info.mTitle.c_str());
  lv_label_set_text(ui_NowPlayingArtist, media_info.mArtist.c_str());

  // Update timestamp for interpolation
  lastMediaUpdateMillis = millis();

  char durationBuf[8];
  formatMsToMinSec(media_info.mDuration, durationBuf, sizeof(durationBuf));
  lv_label_set_text(ui_duration, durationBuf);

  // Update progress immediately
  updateProgressDisplay();
  // Reset sleep timer
  startTime = millis();
  isConnected = true;
}

void setup() {
  /* prepare for possible serial debug */
  Serial.begin(115200);
  initialFreeHeap = esp_get_free_heap_size() / 1024.0;
  esp_rom_printf("Initial free heap: %d KB", initialFreeHeap);
  Bluetooth::Begin("DeskBuddy");
  Bluetooth::Service();
  AppleMediaService::RegisterForNotifications(
      onDataUpdateCallback, AppleMediaService::NotificationLevel::All);
  // xTaskCreatePinnedToCore(handleSleep, "handleSleep", 8192, NULL, 1,
  //                       &handleSleepTask, 1);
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
  ui_init();
  connectWiFi();
  initClock(screen);
}

void loop() {
  float aTemperature = 0.0;
  float aHumidity = 0.0;
  error = sensor.measureLowestPrecision(aTemperature, aHumidity);
  if (error != NO_ERROR) {
    return;
  }
  screen.routine(); /* let the GUI do its work */
  delay(25);

  updateTimeOfDay(screen);

  if (!envSmoothInit) {
    tempSmooth = aTemperature;
    humSmooth = aHumidity;
    envSmoothInit = true;
  } else {
    tempSmooth = (ENV_SMOOTH_ALPHA * aTemperature) +
                 ((1.0f - ENV_SMOOTH_ALPHA) * tempSmooth);
    humSmooth = (ENV_SMOOTH_ALPHA * aHumidity) +
                ((1.0f - ENV_SMOOTH_ALPHA) * humSmooth);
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

  // Periodically update media progress if playing
  if (isConnected &&
      media_info.mPlaybackState ==
          AppleMediaService::MediaInformation::PlaybackState::Playing) {
    updateProgressDisplay();
  }
  Bluetooth::Service();
  delay(500);
}