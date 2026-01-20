#include "display.h"
#include "ui.h"
#include "clock.h"
#include "spotify.h"
#include "wifi_helper.h"
#include <Arduino.h>
#include <SensirionI2cSht4x.h>
#include <Wire.h>
#include <math.h>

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
    ui_init();
    connectWiFi();
    initClock(screen);
    spotifySetup();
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

    updateTimeOfDay(screen);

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

    spotifyLoop();
    delay(500);
}