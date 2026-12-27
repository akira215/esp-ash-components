/*
  cc1101pa
  Project: mqttFan (CasaFan 433.92 MHz bridge)
  License: GNU GENERAL PUBLIC LICENSE Version 3, 29 June 2007
  Author: Akira Shimahara

  CC1101 power amplifier table and PATABLE byte selection, ported from the ESPHome
  cc1101 component (release 2026.12.2 = dev, esphome/components/cc1101/cc1101pa.h).
  The tables hold the measurements of TI design note DN013 (one table per frequency
  band) and are used to pick the PATABLE byte closest to a requested output power.
*/

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

/// @brief One row of a CC1101 PA table (datasheet SWRS061I table 39)
struct PaTableItem
{
    uint8_t value;   ///< PATABLE byte (datasheet table 39)
    uint8_t dbmDiff; ///< step from the previous row in tenths of dB, the table starts at 12.0 dBm

    /// @brief PATABLE byte of the row matching dbmTarget (ESPHome PowerTableItem::find)
    /// @param items     PA table of the frequency band
    /// @param count     rows in the table
    /// @param dbmTarget requested output power in dBm, overwritten with the power really
    ///                  reached by the returned entry (-30.0 dBm when nothing matches)
    /// @return PATABLE byte to load, 0x03 when the request is below the table
    /// @note Rows with a value in 0x61 - 0x6F are skipped: those PA settings are invalid
    ///       (magic numbers derived from TI DN013 / SmartRC logic, as in ESPHome).
    static uint8_t find(const PaTableItem* items, size_t count, float& dbmTarget)
    {
        int32_t dbmi = 120;   // 12.0 dBm above the first row
        const int32_t dbmiTarget = static_cast<int32_t>(std::lround(dbmTarget * 10.0f));
        for (size_t i = 0; i < count; ++i) {
            dbmi -= static_cast<int32_t>(items[i].dbmDiff);
            if (dbmiTarget >= dbmi) {
                if ((items[i].value >= 0x61U) && (items[i].value <= 0x6FU)) {
                    continue;
                }
                dbmTarget = static_cast<float>(dbmi) / 10.0f;
                return items[i].value;
            }
        }
        dbmTarget = -30.0f;
        return 0x03U;
    }
};

/// 300 - 348 MHz band (TI DN013)
inline constexpr PaTableItem PA_TABLE_315[] = {
    { 0xC0, 14 }, // 10.6 dBm
    { 0xC3, 10 }, //  9.6 dBm
    { 0xC6, 11 }, //  8.5 dBm
    { 0xC9, 10 }, //  7.5 dBm
    { 0x81, 12 }, //  6.3 dBm
    { 0x85, 13 }, //  5.0 dBm
    { 0x88, 11 }, //  3.9 dBm
    { 0xCF, 11 }, //  2.8 dBm
    { 0x8D, 11 }, //  1.7 dBm
    { 0x50, 10 }, //  0.7 dBm
    { 0x40, 10 }, // -0.3 dBm
    { 0x3D, 10 }, // -1.3 dBm
    { 0x55, 10 }, // -2.3 dBm
    { 0x39, 11 }, // -3.4 dBm
    { 0x2B, 15 }, // -4.9 dBm
    { 0x29, 16 }, // -6.5 dBm
    { 0x28, 10 }, // -7.5 dBm
    { 0x27, 11 }, // -8.6 dBm
    { 0x26, 12 }, // -9.8 dBm
    { 0x25, 13 }, // -11.1 dBm
    { 0x33, 11 }, // -12.2 dBm
    { 0x1F, 11 }, // -13.3 dBm
    { 0x1D, 12 }, // -14.5 dBm
    { 0x32, 11 }, // -15.6 dBm
    { 0x1A, 10 }, // -16.6 dBm
    { 0x18, 19 }, // -18.5 dBm
    { 0x17, 11 }, // -19.6 dBm
    { 0x0C, 11 }, // -20.7 dBm
    { 0x0A, 15 }, // -22.2 dBm
    { 0x08, 18 }, // -24.0 dBm
    { 0x07, 11 }, // -25.1 dBm
    { 0x06, 13 }, // -26.4 dBm
    { 0x05, 13 }, // -27.7 dBm
    { 0x04, 19 }, // -29.6 dBm
};

/// 378 - 464 MHz band (TI DN013)
inline constexpr PaTableItem PA_TABLE_433[] = {
    { 0xC0, 21 }, //  9.9 dBm
    { 0xC3, 11 }, //  8.8 dBm
    { 0xC6, 10 }, //  7.8 dBm
    { 0xC9, 10 }, //  6.8 dBm
    { 0xCC, 10 }, //  5.8 dBm
    { 0x85, 10 }, //  4.8 dBm
    { 0x88, 12 }, //  3.6 dBm
    { 0x8B, 13 }, //  2.3 dBm
    { 0x8E, 19 }, //  0.4 dBm
    { 0x40, 12 }, // -0.8 dBm
    { 0x3C, 13 }, // -2.1 dBm
    { 0x3A, 10 }, // -3.1 dBm
    { 0x8F, 15 }, // -4.6 dBm
    { 0x37, 10 }, // -5.6 dBm
    { 0x36, 12 }, // -6.8 dBm
    { 0x28, 10 }, // -7.8 dBm
    { 0x26, 21 }, // -9.9 dBm
    { 0x25, 15 }, // -11.4 dBm
    { 0x24, 19 }, // -13.3 dBm
    { 0x1E, 10 }, // -14.3 dBm
    { 0x1C, 12 }, // -15.5 dBm
    { 0x1A, 15 }, // -17.0 dBm
    { 0x18, 18 }, // -18.8 dBm
    { 0x17, 10 }, // -19.8 dBm
    { 0x0C, 12 }, // -21.0 dBm
    { 0x15, 15 }, // -22.5 dBm
    { 0x08, 18 }, // -24.3 dBm
    { 0x07, 10 }, // -25.3 dBm
    { 0x06, 12 }, // -26.5 dBm
    { 0x05, 14 }, // -27.9 dBm
    { 0x04, 16 }, // -29.5 dBm
};

/// 779 - 899 MHz band (TI DN013)
inline constexpr PaTableItem PA_TABLE_868[] = {
    { 0xC0, 13 }, // 10.7 dBm
    { 0xC3, 11 }, //  9.6 dBm
    { 0xC6, 11 }, //  8.5 dBm
    { 0xC9, 10 }, //  7.5 dBm
    { 0xCC, 10 }, //  6.5 dBm
    { 0xCE, 10 }, //  5.5 dBm
    { 0x84, 11 }, //  4.4 dBm
    { 0x87, 10 }, //  3.4 dBm
    { 0xCF, 10 }, //  2.4 dBm
    { 0x8C, 13 }, //  1.1 dBm
    { 0x50, 14 }, // -0.3 dBm
    { 0x40, 12 }, // -1.5 dBm
    { 0x3F, 11 }, // -2.6 dBm
    { 0x55, 10 }, // -3.6 dBm
    { 0x57, 12 }, // -4.8 dBm
    { 0x8F, 12 }, // -6.0 dBm
    { 0x2A, 14 }, // -7.4 dBm
    { 0x28, 16 }, // -9.0 dBm
    { 0x26, 20 }, // -11.0 dBm
    { 0x25, 15 }, // -12.5 dBm
    { 0x24, 18 }, // -14.3 dBm
    { 0x1D, 14 }, // -15.7 dBm
    { 0x1B, 13 }, // -17.0 dBm
    { 0x19, 16 }, // -18.6 dBm
    { 0x22, 10 }, // -19.6 dBm
    { 0x0D, 15 }, // -21.1 dBm
    { 0x0B, 12 }, // -22.3 dBm
    { 0x09, 15 }, // -23.8 dBm
    { 0x21, 10 }, // -24.8 dBm
    { 0x13, 17 }, // -26.5 dBm
    { 0x05, 12 }, // -27.7 dBm
    { 0x12, 12 }, // -28.9 dBm
};

/// 900 - 928 MHz band (TI DN013)
inline constexpr PaTableItem PA_TABLE_915[] = {
    { 0xC0, 26 }, //  9.4 dBm
    { 0xC3, 11 }, //  8.3 dBm
    { 0xC6, 11 }, //  7.2 dBm
    { 0xC9, 10 }, //  6.2 dBm
    { 0xCD, 12 }, //  5.0 dBm
    { 0x84, 11 }, //  3.9 dBm
    { 0x87, 10 }, //  2.9 dBm
    { 0x8A, 11 }, //  1.8 dBm
    { 0x8D, 13 }, //  0.5 dBm
    { 0x8E, 11 }, // -0.6 dBm
    { 0x51, 10 }, // -1.6 dBm
    { 0x3E, 11 }, // -2.7 dBm
    { 0x3B, 11 }, // -3.8 dBm
    { 0x39, 13 }, // -5.1 dBm
    { 0x2B, 13 }, // -6.4 dBm
    { 0x36, 15 }, // -7.9 dBm
    { 0x35, 14 }, // -9.3 dBm
    { 0x26, 16 }, // -10.9 dBm
    { 0x25, 14 }, // -12.3 dBm
    { 0x24, 18 }, // -14.1 dBm
    { 0x1D, 14 }, // -15.5 dBm
    { 0x1B, 13 }, // -16.8 dBm
    { 0x19, 15 }, // -18.3 dBm
    { 0x18, 10 }, // -19.3 dBm
    { 0x17, 10 }, // -20.3 dBm
    { 0x0C, 11 }, // -21.4 dBm
    { 0x0A, 13 }, // -22.7 dBm
    { 0x08, 16 }, // -24.3 dBm
    { 0x13, 19 }, // -26.2 dBm
    { 0x05, 11 }, // -27.3 dBm
    { 0x12, 13 }, // -28.6 dBm
    { 0x03, 12 }, // -29.8 dBm
};

/// @brief PA table of the band that contains freqHz (ESPHome set_output_power thresholds)
/// @param count number of rows of the returned table
/// @return table to use, nullptr when the frequency sits in a gap between two bands:
///         the caller then keeps ESPHome's 0xC0 default
inline const PaTableItem* paTableForFrequency(uint32_t freqHz, size_t& count)
{
    if ((freqHz >= 300000000U) && (freqHz <= 348000000U)) {
        count = sizeof(PA_TABLE_315) / sizeof(PA_TABLE_315[0]);
        return PA_TABLE_315;
    }
    if ((freqHz >= 378000000U) && (freqHz <= 464000000U)) {
        count = sizeof(PA_TABLE_433) / sizeof(PA_TABLE_433[0]);
        return PA_TABLE_433;
    }
    if ((freqHz >= 779000000U) && (freqHz < 900000000U)) {
        count = sizeof(PA_TABLE_868) / sizeof(PA_TABLE_868[0]);
        return PA_TABLE_868;
    }
    if ((freqHz >= 900000000U) && (freqHz <= 928000000U)) {
        count = sizeof(PA_TABLE_915) / sizeof(PA_TABLE_915[0]);
        return PA_TABLE_915;
    }
    count = 0;
    return nullptr;
}
