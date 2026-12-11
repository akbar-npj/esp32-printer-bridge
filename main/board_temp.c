#include "board_temp.h"

#include <stdint.h>

#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32

/*
 * Legacy PHY helper, still linked in from librtc.a on the original ESP32.
 * It returns degrees Fahrenheit as an 8-bit value and powers the sensor up
 * for the duration of the call.  IDF 5.5 no longer ships a header for it,
 * so declare it here; the symbol name (including the typo) is the ABI.
 */
extern uint8_t temprature_sens_read(void);

bool board_temp_read_c(float *celsius)
{
    uint8_t f = temprature_sens_read();
    float c = (f - 32.0f) / 1.8f;

    if (c < -40.0f || c > 125.0f) {
        return false;
    }
    *celsius = c;
    return true;
}

#else /* newer chips have a supported driver */

#include "driver/temperature_sensor.h"

static temperature_sensor_handle_t s_sensor;
static bool s_sensor_ready;

bool board_temp_read_c(float *celsius)
{
    if (!s_sensor_ready) {
        temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
        if (temperature_sensor_install(&cfg, &s_sensor) != ESP_OK ||
                temperature_sensor_enable(s_sensor) != ESP_OK) {
            return false;
        }
        s_sensor_ready = true;
    }

    float c;
    if (temperature_sensor_get_celsius(s_sensor, &c) != ESP_OK) {
        return false;
    }
    *celsius = c;
    return true;
}

#endif
