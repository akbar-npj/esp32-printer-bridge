#pragma once

#include <stdbool.h>

/*
 * Reads the chip's internal temperature sensor.
 *
 * The plain ESP32 (WT32-ETH01) has no supported IDF temperature_sensor
 * driver; only the PHY-owned sensor exists.  This returns the PHY's reading,
 * which is the die temperature and only accurate to a few degrees.  It is
 * meant for "is the board cooking?" not for a calibrated ambient measurement.
 *
 * Returns false when the reading is unavailable or implausible.
 */
bool board_temp_read_c(float *celsius);
