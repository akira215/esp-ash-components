/*
  cc1101
  Project: mqttFan (CasaFan 433.92 MHz bridge)
  License: GNU GENERAL PUBLIC LICENSE Version 3, 29 June 2007
  Author: Akira Shimahara

  SPI driver for the TI CC1101, see cc1101.h for the wiring and a usage example.
  Register map, timings and formulas come from the CC1101 datasheet (SWRS061I).
*/

#include "cc1101.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

#include "cc1101pa.h"
#include "esp_clk_tree.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/gpio_hal.h"

static const char *TAG = "CC1101";

namespace
{
/// Header byte layout (datasheet section 10.1): burst = bit 6, read = bit 7, address = bits 5:0
constexpr uint8_t kAddrMask = 0x3F;
constexpr uint8_t kFlagBurst = 0x40;
constexpr uint8_t kFlagRead = 0x80;

/// TXBYTES / RXBYTES low field, bit 7 carries the underflow / overflow flag
constexpr uint8_t kFifoCountMask = 0x7F;
constexpr uint8_t kFifoOverflowMask = 0x80;

/// Chip status byte sent on SO during the header byte: bit 7 = CHIP_RDYn
constexpr uint8_t kChipReadyMask = 0x80;

/// MARCSTATE.MARC_STATE field
constexpr uint8_t kMarcStateMask = 0x1F;

/// Register bit fields
constexpr uint8_t kModFormatMask = 0x70; ///< MDMCFG2.MOD_FORMAT
constexpr uint8_t kSyncModeMask = 0x07;  ///< MDMCFG2.SYNC_MODE
constexpr uint8_t kDcFilterOffMask = 0x80; ///< MDMCFG2.DEM_DCFILT_OFF
constexpr uint8_t kDrateExpMask = 0x0F;  ///< MDMCFG4.DRATE_E
constexpr uint8_t kChanBwMask = 0xF0;    ///< MDMCFG4.CHANBW_E / CHANBW_M
constexpr uint8_t kPaPowerMask = 0x07;   ///< FREND0.PA_POWER

/// Widest legal exponent / mantissa values
constexpr uint8_t kMaxDrateE = 15;       ///< MDMCFG4.DRATE_E
constexpr uint8_t kMaxDeviationE = 7;    ///< DEVIATN.DEVIATION_E
constexpr uint8_t kMaxDeviationM = 7;    ///< DEVIATN.DEVIATION_M
constexpr uint8_t kMaxChanBwE = 3;       ///< MDMCFG4.CHANBW_E
constexpr uint8_t kMaxChanBwM = 3;       ///< MDMCFG4.CHANBW_M

/// FSCTRL1.FREQ_IF is written through a 5 bit field in ESPHome (cc1101defs.h)
constexpr uint8_t kFreqIfMask = 0x1F;

/// ESPHome schema validation ranges (esphome/components/cc1101/__init__.py, CONFIG_MAP)
constexpr uint32_t kMinFrequencyHz       = 300000000;  ///< `frequency:` 300 MHz
constexpr uint32_t kMaxFrequencyHz       = 928000000;  ///< `frequency:` 928 MHz
constexpr float    kMinOutputPowerDbm    = -30.0f;     ///< `output_power:` -30 dBm
constexpr float    kMaxOutputPowerDbm    = 11.0f;      ///< `output_power:` +11 dBm
constexpr float    kMinSymbolRateBaud    = 600.0f;     ///< `symbol_rate:` 600 Bd
constexpr float    kMaxSymbolRateBaud    = 500000.0f;  ///< `symbol_rate:` 500 kBd
constexpr uint32_t kMinFilterBandwidthHz = 58000;      ///< `filter_bandwidth:` 58 kHz
constexpr uint32_t kMaxFilterBandwidthHz = 812000;     ///< `filter_bandwidth:` 812 kHz
constexpr uint32_t kMinIfFrequencyHz     = 25000;      ///< `if_frequency:` 25 kHz
constexpr uint32_t kMaxIfFrequencyHz     = 788000;     ///< `if_frequency:` 788 kHz

/// ESPHome's own fallback PATABLE byte when the frequency sits between two PA tables
constexpr uint8_t kDefaultPaValue = 0xC0;

/// @brief ESPHome's cc1101 state image for 0x00 - 0x28 (IOCFG2 .. RCCTRL0) with every
///        default option value (ESPHome 2026.12.2, cc1101.cpp constructor + CONFIG_MAP).
///        Only FSCTRL1, FREQ2..0, MDMCFG4, MDMCFG3, MDMCFG2 and FREND0 depend on the
///        configured frequency / output power / symbol rate / filter bandwidth / IF
///        frequency / modulation / DC filter: loadRadioProfile() patches those bytes.
///   0x0B FSCTRL1 = 0x06 (IF 153 kHz)     0x10 MDMCFG4 = 0x87 (203 kHz, DRATE_E 7)
///   0x11 MDMCFG3 = 0x93 (DRATE_M 147)    0x12 MDMCFG2 = 0x32 (ASK/OOK, SYNC 16/16)
///   0x08 PKTCTRL0 = 0x32 (async serial)  0x1B AGCCTRL2 = 0xC7  0x1D AGCCTRL0 = 0xB1
constexpr uint8_t kRadioBaseImage[] = {
    0x0D, 0x2E, 0x0D, 0x07, 0xD3, 0x91, 0xFF, 0x04, 0x32, 0x00, 0x00, 0x06, 0x00,
    0x10, 0xB0, 0x71, 0x87, 0x93, 0x32, 0x22, 0xF8, 0x47, 0x07, 0x30, 0x14, 0x36,
    0x6C, 0xC7, 0x00, 0xB1, 0x87, 0x6B, 0xF8, 0x95, 0x11, 0xA9, 0x0A, 0x20, 0x0D,
    0x41, 0x00,
};

/// @brief Split a float into exponent and mantissa the way ESPHome does
///        (cc1101.cpp split_float, ESPHome 2026.12.2 / upstream esphome PR)
/// @param value  number to decompose, e.g. DRATE * 2^28 / f_XOSC
/// @param mbits  mantissa bits of the register field (8 for DRATE, 2 for CHANBW)
/// @param e      exponent field
/// @param m      mantissa field, 0 when value fits below 2^mbits
void splitFloat(float value, int mbits, uint8_t& e, uint32_t& m)
{
    int eTmp = 0;
    const float mTmp = std::frexp(value, &eTmp);
    if (eTmp <= mbits) {
        e = 0;
        m = 0;
        return;
    }
    e = static_cast<uint8_t>(eTmp - mbits - 1);
    m = static_cast<uint32_t>(((mTmp * 2.0f - 1.0f) * static_cast<float>(1UL << (mbits + 1))) + 1.0f) >> 1;
    if (m == (1UL << mbits)) {
        e = static_cast<uint8_t>(e + 1U);
        m = 0;
    }
}

/// @brief ESPHome's ModulationStrings: name of a MOD_FORMAT code, for the profile log line
const char* modulationName(Cc1101::modulation_t mod)
{
    switch (mod) {
        case Cc1101::MOD_2FSK:    return "2-FSK";
        case Cc1101::MOD_GFSK:    return "GFSK";
        case Cc1101::MOD_ASK_OOK: return "ASK/OOK";
        case Cc1101::MOD_4FSK:    return "4-FSK";
        case Cc1101::MOD_MSK:     return "MSK";
        default:                  return "unknown";
    }
}

/// @brief True once timeoutMs elapsed since start
bool elapsed(TickType_t start, uint32_t timeoutMs)
{
    return (xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeoutMs);
}

/// RX task parameters
constexpr uint32_t    kRxTaskStack  = 4096;  ///< stack size in bytes
constexpr UBaseType_t kRxTaskPrio   = 5;     ///< task priority
constexpr uint32_t    kStatusPeriodMs = 1000; ///< period of the RX status log line

/// ESPHome's remote_receiver log tag for the `dump: raw` lines
const char *const kRawTag = "remote.raw";

/// GPIO HAL context of the ESP32-C6 port, only used to toggle the output enable bit of
/// the GDO0 pin without touching the GPIO matrix routing of the RMT TX signal (this is
/// what ESPHome's ESP32InternalGPIOPin::pin_mode does for its begin_tx/begin_rx).
gpio_hal_context_t s_gpioHal = { GPIO_HAL_GET_HW(0) };

/// @brief ESPHome's buf_append_printf(): append a formatted string to buf, return the new
///        position capped at size (a full buffer reports size, so the caller knows to flush)
__attribute__((format(printf, 4, 5)))
size_t bufAppendPrintf(char *buf, size_t size, size_t pos, const char *fmt, ...)
{
    if (pos >= size) {
        return size;
    }
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(buf + pos, size - pos, fmt, args);
    va_end(args);
    if (written < 0) {
        return pos;
    }
    return std::min(pos + static_cast<size_t>(written), size);
}

/// @brief Print a raw timing vector exactly like ESPHome's remote_base RawDumper (release
///        2026.12.2): "Received Raw: 420, -420, 780, ..." - decimal, ", " separated, marks
///        positive, spaces negative, microseconds, 256 byte buffer with a two space indented
///        continuation line when it fills up. The trailing idle entry is not printed (it
///        only terminates the frame).
#ifdef CONFIG_CC1101_PRINT_RAW_TIMINGS
void logRawTimings(const std::vector<int32_t>& timings)
{
    if (timings.size() < 2) {
        return;
    }
    const size_t count = timings.size() - 1U;   // the appended +/-idleUs entry is not part of the frame

    char buffer[256];
    size_t pos = bufAppendPrintf(buffer, sizeof(buffer), 0, "Received Raw: ");
    for (size_t i = 0; i < count; ++i) {
        const int32_t value = timings[i];
        const size_t prevPos = pos;

        if ((i + 1U) < count) {
            pos = bufAppendPrintf(buffer, sizeof(buffer), pos, "%" PRId32 ", ", value);
        } else {
            pos = bufAppendPrintf(buffer, sizeof(buffer), pos, "%" PRId32, value);
        }

        if (pos >= (sizeof(buffer) - 1U)) {
            // buffer full: drop the partial value, flush and continue with a two space indent
            buffer[prevPos] = '\0';
            ESP_LOGI(kRawTag, "%s", buffer);
            if ((i + 1U) < count) {
                pos = bufAppendPrintf(buffer, sizeof(buffer), 0, "  %" PRId32 ", ", value);
            } else {
                pos = bufAppendPrintf(buffer, sizeof(buffer), 0, "  %" PRId32, value);
            }
        }
    }
    if (pos != 0U) {
        ESP_LOGI(kRawTag, "%s", buffer);
    }
}
#endif // CONFIG_CC1101_PRINT_RAW_TIMINGS
} // namespace

Cc1101::Cc1101()
    : _host(static_cast<spi_host_device_t>(CONFIG_CC1101_SPI_HOST)),
     _csPin(static_cast<gpio_num_t>(CONFIG_CC1101_PIN_CS))
{
    // Chip select first: preload the output latch high so CSn never glitches low at boot
    (void)gpio_set_level(_csPin, 1);

    gpio_config_t ioCfg = {};
    ioCfg.pin_bit_mask = 1ULL << static_cast<uint32_t>(_csPin);
    ioCfg.mode = GPIO_MODE_OUTPUT;
    ioCfg.pull_up_en = GPIO_PULLUP_DISABLE;
    ioCfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    ioCfg.intr_type = GPIO_INTR_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&ioCfg));

    spi_bus_config_t busCfg = {};
    busCfg.mosi_io_num = CONFIG_CC1101_PIN_MOSI;
    busCfg.miso_io_num = CONFIG_CC1101_PIN_MISO;
    busCfg.sclk_io_num = CONFIG_CC1101_PIN_SCK;
    busCfg.quadwp_io_num = -1;
    busCfg.quadhd_io_num = -1;
    busCfg.data4_io_num = -1;
    busCfg.data5_io_num = -1;
    busCfg.data6_io_num = -1;
    busCfg.data7_io_num = -1;
    busCfg.max_transfer_sz = static_cast<int>(kMaxTransfer);
    ESP_ERROR_CHECK(spi_bus_initialize(_host, &busCfg, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t devCfg = {};
    devCfg.mode = 0;                                        // CPOL = 0, CPHA = 0
    devCfg.clock_speed_hz = static_cast<int>(CONFIG_CC1101_SPI_CLOCK_HZ);
    devCfg.spics_io_num = -1;                               // CSn is driven manually, a burst must keep it low
    devCfg.queue_size = 1;
    ESP_ERROR_CHECK(spi_bus_add_device(_host, &devCfg, &_dev));
}

Cc1101::~Cc1101()
{
    // Stop the RX path first: the task owns the raw buffer and must not outlive the driver
    const esp_err_t rxErr = stopRawRx();
    if (rxErr != ESP_OK) {
        ESP_LOGW(TAG, "stop raw RX failed: %s", esp_err_to_name(rxErr));
    }
    _releaseRawTx();

    if (_dev != nullptr) {
        const esp_err_t devErr = spi_bus_remove_device(_dev);
        if (devErr != ESP_OK) {
            ESP_LOGW(TAG, "remove SPI device failed: %s", esp_err_to_name(devErr));
        }
        _dev = nullptr;
    }

    const esp_err_t busErr = spi_bus_free(_host);
    if (busErr != ESP_OK) {
        ESP_LOGW(TAG, "free SPI bus failed: %s", esp_err_to_name(busErr));
    }
}

esp_err_t Cc1101::_setCs(bool asserted)
{
    return gpio_set_level(_csPin, asserted ? 0 : 1);
}

esp_err_t Cc1101::_transfer(size_t len)
{
    if (len == 0 || len > kMaxTransfer) {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = _setCs(true);
    if (err != ESP_OK) {
        return err;
    }

    spi_transaction_t trans = {};
    trans.length = len * 8;   // length is expressed in bits
    trans.tx_buffer = _txBuf;
    trans.rx_buffer = _rxBuf;

    err = spi_device_polling_transmit(_dev, &trans);

    const esp_err_t csErr = _setCs(false);
    return (err == ESP_OK) ? csErr : err;
}

// -------------------------------------------------------------------------
// Low level register access
// -------------------------------------------------------------------------

esp_err_t Cc1101::_writeRegRaw(uint8_t addr, uint8_t value)
{
    _txBuf[0] = static_cast<uint8_t>(addr & kAddrMask);
    _txBuf[1] = value;
    return _transfer(2);
}

esp_err_t Cc1101::_readRegRaw(uint8_t addr, uint8_t& value)
{
    _txBuf[0] = static_cast<uint8_t>(kFlagRead | (addr & kAddrMask));   // single access
    _txBuf[1] = 0x00;
    const esp_err_t err = _transfer(2);
    if (err == ESP_OK) {
        value = _rxBuf[1];
    }
    return err;
}

esp_err_t Cc1101::_readStatusRaw(uint8_t addr, uint8_t& value)
{
    // Status registers (0x30 - 0x3D) are read with the burst bit set, one at a time
    _txBuf[0] = static_cast<uint8_t>(kFlagRead | kFlagBurst | (addr & kAddrMask));
    _txBuf[1] = 0x00;
    const esp_err_t err = _transfer(2);
    if (err == ESP_OK) {
        value = _rxBuf[1];
    }
    return err;
}

esp_err_t Cc1101::_strobeRaw(uint8_t cmd, uint8_t* statusByte)
{
    _txBuf[0] = static_cast<uint8_t>(cmd & kAddrMask);   // single byte, no data
    const esp_err_t err = _transfer(1);
    if (err == ESP_OK && statusByte != nullptr) {
        *statusByte = _rxBuf[0];   // chip status byte clocked out during the header
    }
    return err;
}

esp_err_t Cc1101::_modifyReg(uint8_t addr, uint8_t mask, uint8_t value)
{
    uint8_t reg = 0;
    esp_err_t err = _readRegRaw(addr, reg);
    if (err != ESP_OK) {
        return err;
    }
    reg = static_cast<uint8_t>((reg & static_cast<uint8_t>(~mask)) | (value & mask));
    return _writeRegRaw(addr, reg);
}

uint8_t Cc1101::_statusByte(status_t reg)
{
    uint8_t value = 0xFF;
    const esp_err_t err = _readStatusRaw(static_cast<uint8_t>(reg), value);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "read status 0x%02X failed: %s", static_cast<unsigned>(reg), esp_err_to_name(err));
        return 0xFF;
    }
    return value;
}

// -------------------------------------------------------------------------
// Wait helpers
// -------------------------------------------------------------------------

esp_err_t Cc1101::_waitChipReady(uint32_t timeoutMs)
{
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        uint8_t status = 0;
        const esp_err_t err = _strobeRaw(SNOP, &status);
        if (err != ESP_OK) {
            return err;
        }
        if ((status & kChipReadyMask) == 0) {   // CHIP_RDYn low: crystal is running
            return ESP_OK;
        }
        if (elapsed(start, timeoutMs)) {
            ESP_LOGE(TAG, "chip not ready after %u ms", static_cast<unsigned>(timeoutMs));
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

esp_err_t Cc1101::_waitMarcState(marcstate_t state, uint32_t timeoutMs)
{
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        uint8_t raw = 0;
        const esp_err_t err = _readStatusRaw(static_cast<uint8_t>(MARCSTATE), raw);
        if (err != ESP_OK) {
            return err;
        }
        if (static_cast<marcstate_t>(raw & kMarcStateMask) == state) {
            return ESP_OK;
        }
        if (elapsed(start, timeoutMs)) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

esp_err_t Cc1101::_waitRxFifoBytes(size_t count, uint32_t timeoutMs)
{
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        uint8_t raw = 0;
        const esp_err_t err = _readStatusRaw(static_cast<uint8_t>(RXBYTES), raw);
        if (err != ESP_OK) {
            return err;
        }
        if (static_cast<size_t>(raw & kFifoCountMask) >= count) {
            return ESP_OK;
        }
        if (elapsed(start, timeoutMs)) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// -------------------------------------------------------------------------
// Lifecycle
// -------------------------------------------------------------------------

esp_err_t Cc1101::init()
{
    esp_err_t err = reset();
    if (err != ESP_OK) {
        return err;
    }

    uint8_t partNum = 0;
    err = _readStatusRaw(static_cast<uint8_t>(PARTNUM), partNum);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t version = 0;
    err = _readStatusRaw(static_cast<uint8_t>(VERSION), version);
    if (err != ESP_OK) {
        return err;
    }

    if (partNum != kPartNumber || version != kVersion) {
        ESP_LOGE(TAG, "unexpected chip PARTNUM=0x%02X VERSION=0x%02X (expected 0x%02X / 0x%02X)",
                 static_cast<unsigned>(partNum), static_cast<unsigned>(version),
                 static_cast<unsigned>(kPartNumber), static_cast<unsigned>(kVersion));
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "CC1101 detected (PARTNUM=0x%02X, VERSION=0x%02X)",
             static_cast<unsigned>(partNum), static_cast<unsigned>(version));

    return strobe(SIDLE);
}

esp_err_t Cc1101::reset()
{
    esp_err_t err = _strobeRaw(SRES);
    if (err != ESP_OK) {
        return err;
    }

    // SRES is executed when CSn goes high, then wait for CHIP_RDYn (SO) to go low
    vTaskDelay(pdMS_TO_TICKS(2));
    return _waitChipReady(100);
}

esp_err_t Cc1101::strobe(strobe_t cmd)
{
    return _strobeRaw(static_cast<uint8_t>(cmd));
}

// -------------------------------------------------------------------------
// Raw access
// -------------------------------------------------------------------------

esp_err_t Cc1101::writeRegister(reg_t reg, uint8_t value)
{
    return _writeRegRaw(static_cast<uint8_t>(reg), value);
}

esp_err_t Cc1101::readRegister(reg_t reg, uint8_t& value)
{
    return _readRegRaw(static_cast<uint8_t>(reg), value);
}

esp_err_t Cc1101::writeBurst(reg_t reg, const uint8_t* data, size_t len)
{
    if (data == nullptr || len == 0 || len > kFifoSize) {
        return ESP_ERR_INVALID_ARG;
    }

    _txBuf[0] = static_cast<uint8_t>(kFlagBurst | (static_cast<uint8_t>(reg) & kAddrMask));
    std::memcpy(&_txBuf[1], data, len);
    return _transfer(len + 1);
}

esp_err_t Cc1101::readBurst(reg_t reg, uint8_t* data, size_t len)
{
    if (data == nullptr || len == 0 || len > kFifoSize) {
        return ESP_ERR_INVALID_ARG;
    }

    _txBuf[0] = static_cast<uint8_t>(kFlagRead | kFlagBurst | (static_cast<uint8_t>(reg) & kAddrMask));
    std::memset(&_txBuf[1], 0x00, len);
    const esp_err_t err = _transfer(len + 1);
    if (err == ESP_OK) {
        std::memcpy(data, &_rxBuf[1], len);
    }
    return err;
}

esp_err_t Cc1101::readStatus(status_t reg, uint8_t& value)
{
    return _readStatusRaw(static_cast<uint8_t>(reg), value);
}

// -------------------------------------------------------------------------
// Identification and status
// -------------------------------------------------------------------------

uint8_t Cc1101::getPartNumber()
{
    return _statusByte(PARTNUM);
}

uint8_t Cc1101::getVersion()
{
    return _statusByte(VERSION);
}

uint8_t Cc1101::getMarcState()
{
    const uint8_t raw = _statusByte(MARCSTATE);
    return (raw == 0xFF) ? 0xFF : static_cast<uint8_t>(raw & kMarcStateMask);
}

uint8_t Cc1101::getRssiRaw()
{
    return _statusByte(RSSI);
}

uint8_t Cc1101::getLqi()
{
    return _statusByte(LQI);
}

float Cc1101::getRssiDbm()
{
    // Datasheet section 17.3: 2's complement, 0.5 dB resolution, offset 74 dB at 433 MHz
    const uint8_t raw = getRssiRaw();
    const float rssi = (raw >= 0x80) ? (static_cast<float>(static_cast<int16_t>(raw) - 256) / 2.0f)
                                     : (static_cast<float>(raw) / 2.0f);
    return rssi - kRssiOffsetDbm;
}

uint8_t Cc1101::getTxFifoBytes()
{
    const uint8_t raw = _statusByte(TXBYTES);
    return (raw == 0xFF) ? 0xFF : static_cast<uint8_t>(raw & kFifoCountMask);
}

uint8_t Cc1101::getRxFifoBytes()
{
    const uint8_t raw = _statusByte(RXBYTES);
    return (raw == 0xFF) ? 0xFF : static_cast<uint8_t>(raw & kFifoCountMask);
}

// -------------------------------------------------------------------------
// Radio configuration
// -------------------------------------------------------------------------

bool Cc1101::_freqToWord(uint32_t freqHz, uint32_t& word)
{
    // f_carrier = FREQ * f_XOSC / 2^16 (datasheet 0x0D - 0x0F)
    const uint64_t freqWord = (static_cast<uint64_t>(freqHz) << 16) / kXoscHz;
    if ((freqWord == 0) || (freqWord > 0xFFFFFFULL)) {
        return false;
    }
    word = static_cast<uint32_t>(freqWord);
    return true;
}

esp_err_t Cc1101::setFrequency(uint32_t freqHz)
{
    uint32_t freqWord = 0;
    if (!_freqToWord(freqHz, freqWord)) {
        ESP_LOGE(TAG, "frequency %u Hz out of range", static_cast<unsigned>(freqHz));
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = strobe(SIDLE);   // the frequency may only be updated in IDLE
    if (err != ESP_OK) {
        return err;
    }

    const uint8_t regs[3] = {
        static_cast<uint8_t>((freqWord >> 16) & 0xFF),
        static_cast<uint8_t>((freqWord >> 8) & 0xFF),
        static_cast<uint8_t>(freqWord & 0xFF),
    };
    err = writeBurst(FREQ2, regs, sizeof(regs));
    if (err == ESP_OK) {
        _freqHz = freqHz;
    }
    return err;
}

uint32_t Cc1101::getFrequency() const
{
    return _freqHz;
}

esp_err_t Cc1101::setChannel(uint8_t channel)
{
    return _writeRegRaw(static_cast<uint8_t>(CHANNR), channel);
}

esp_err_t Cc1101::setModulation(modulation_t mod)
{
    return _modifyReg(static_cast<uint8_t>(MDMCFG2), kModFormatMask,
                      static_cast<uint8_t>(static_cast<uint8_t>(mod) << 4));
}

esp_err_t Cc1101::setDataRate(uint32_t baudRate)
{
    // R_DATA = (256 + DRATE_M) * 2^DRATE_E * f_XOSC / 2^28 (datasheet 0x10 / 0x11)
    if (baudRate == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t bestE = 0;
    uint8_t bestM = 0;
    uint64_t bestError = UINT64_MAX;
    for (uint8_t e = 0; e <= kMaxDrateE; ++e) {
        for (uint16_t m = 0; m <= 255; ++m) {
            const uint64_t rate = ((static_cast<uint64_t>(256 + m) << e) * kXoscHz) >> 28;
            const uint64_t error = (rate > baudRate) ? (rate - baudRate)
                                                     : (static_cast<uint64_t>(baudRate) - rate);
            if (error < bestError) {
                bestError = error;
                bestE = e;
                bestM = static_cast<uint8_t>(m);
            }
        }
    }

    const esp_err_t err = _modifyReg(static_cast<uint8_t>(MDMCFG4), kDrateExpMask, bestE);
    if (err != ESP_OK) {
        return err;
    }
    return _writeRegRaw(static_cast<uint8_t>(MDMCFG3), bestM);
}

esp_err_t Cc1101::setDeviation(uint32_t deviationHz)
{
    // f_dev = (8 + DEVIATION_M) * 2^DEVIATION_E * f_XOSC / 2^17 (datasheet 0x15)
    if (deviationHz == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t bestE = 0;
    uint8_t bestM = 0;
    uint64_t bestError = UINT64_MAX;
    for (uint8_t e = 0; e <= kMaxDeviationE; ++e) {
        for (uint8_t m = 0; m <= kMaxDeviationM; ++m) {
            const uint64_t dev = ((static_cast<uint64_t>(8 + m) << e) * kXoscHz) >> 17;
            const uint64_t error = (dev > deviationHz) ? (dev - deviationHz)
                                                       : (static_cast<uint64_t>(deviationHz) - dev);
            if (error < bestError) {
                bestError = error;
                bestE = e;
                bestM = m;
            }
        }
    }

    return _writeRegRaw(static_cast<uint8_t>(DEVIATN), static_cast<uint8_t>((bestE << 4) | bestM));
}

esp_err_t Cc1101::setRxFilterBandwidth(uint32_t bandwidthHz)
{
    // BW = f_XOSC / (8 * (4 + CHANBW_M) * 2^CHANBW_E) (datasheet 0x10)
    if (bandwidthHz == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t bestE = 0;
    uint8_t bestM = 0;
    uint64_t bestError = UINT64_MAX;
    for (uint8_t e = 0; e <= kMaxChanBwE; ++e) {
        for (uint8_t m = 0; m <= kMaxChanBwM; ++m) {
            const uint64_t den = 8ULL * static_cast<uint64_t>(4 + m) * (1ULL << e);
            const uint64_t bw = kXoscHz / den;
            const uint64_t error = (bw > bandwidthHz) ? (bw - bandwidthHz)
                                                      : (static_cast<uint64_t>(bandwidthHz) - bw);
            if (error < bestError) {
                bestError = error;
                bestE = e;
                bestM = m;
            }
        }
    }

    return _modifyReg(static_cast<uint8_t>(MDMCFG4), kChanBwMask,
                      static_cast<uint8_t>((bestE << 6) | (bestM << 4)));
}

esp_err_t Cc1101::setSyncMode(sync_mode_t mode)
{
    return _modifyReg(static_cast<uint8_t>(MDMCFG2), kSyncModeMask, static_cast<uint8_t>(mode));
}

esp_err_t Cc1101::setDcBlockingFilter(bool enable)
{
    // DEM_DCFILT_OFF (bit 7): 1 disables the DC blocking filter
    return _modifyReg(static_cast<uint8_t>(MDMCFG2), kDcFilterOffMask,
                      enable ? 0x00 : kDcFilterOffMask);
}

esp_err_t Cc1101::setSyncWord(uint16_t syncWord)
{
    const uint8_t regs[2] = {
        static_cast<uint8_t>((syncWord >> 8) & 0xFF),
        static_cast<uint8_t>(syncWord & 0xFF),
    };
    return writeBurst(SYNC1, regs, sizeof(regs));
}

esp_err_t Cc1101::setPacketLength(uint8_t len)
{
    return _writeRegRaw(static_cast<uint8_t>(PKTLEN), len);
}

esp_err_t Cc1101::writePaTable(const uint8_t* table, size_t len)
{
    if (len > kPaTableSize) {
        return ESP_ERR_INVALID_ARG;
    }
    return writeBurst(PATABLE, table, len);
}

esp_err_t Cc1101::setPaPower(uint8_t index)
{
    if (index > kPaPowerMask) {
        return ESP_ERR_INVALID_ARG;
    }
    return _modifyReg(static_cast<uint8_t>(FREND0), kPaPowerMask, index);
}

// -------------------------------------------------------------------------
// FIFO and packet mode
// -------------------------------------------------------------------------

esp_err_t Cc1101::writeTxFifo(const uint8_t* data, size_t len)
{
    return writeBurst(TXFIFO, data, len);
}

esp_err_t Cc1101::readRxFifo(uint8_t* data, size_t len)
{
    return readBurst(RXFIFO, data, len);
}

esp_err_t Cc1101::transmit(const uint8_t* data, size_t len, uint32_t timeoutMs)
{
    // Variable packet length mode: the first byte pushed in the FIFO is the payload length
    if (data == nullptr || len == 0 || len > (kFifoSize - 1)) {
        ESP_LOGE(TAG, "invalid TX length %u", static_cast<unsigned>(len));
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = strobe(SIDLE);
    if (err != ESP_OK) {
        return err;
    }
    err = strobe(SFTX);   // drop anything left in the TX FIFO
    if (err != ESP_OK) {
        return err;
    }

    _txBuf[0] = static_cast<uint8_t>(kFlagBurst | (static_cast<uint8_t>(TXFIFO) & kAddrMask));
    _txBuf[1] = static_cast<uint8_t>(len);
    std::memcpy(&_txBuf[2], data, len);
    err = _transfer(len + 2);
    if (err != ESP_OK) {
        return err;
    }

    err = strobe(STX);
    if (err != ESP_OK) {
        return err;
    }

    // The packet is out when the TX FIFO is empty and the state machine has left TX
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        uint8_t txBytes = 0;
        err = _readStatusRaw(static_cast<uint8_t>(TXBYTES), txBytes);
        if (err != ESP_OK) {
            return err;
        }
        uint8_t marcState = 0;
        err = _readStatusRaw(static_cast<uint8_t>(MARCSTATE), marcState);
        if (err != ESP_OK) {
            return err;
        }
        if (((txBytes & kFifoCountMask) == 0) &&
            (static_cast<marcstate_t>(marcState & kMarcStateMask) != MARC_TX)) {
            return ESP_OK;
        }
        if (elapsed(start, timeoutMs)) {
            ESP_LOGW(TAG, "TX timeout");
            (void)strobe(SIDLE);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

esp_err_t Cc1101::receive(uint8_t* buffer, size_t maxLen, size_t& received, uint32_t timeoutMs)
{
    received = 0;
    if (buffer == nullptr || maxLen == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = strobe(SIDLE);
    if (err != ESP_OK) {
        return err;
    }
    err = strobe(SFRX);   // flush the RX FIFO
    if (err != ESP_OK) {
        return err;
    }
    err = strobe(SRX);
    if (err != ESP_OK) {
        return err;
    }
    err = _waitMarcState(MARC_RX, timeoutMs);
    if (err != ESP_OK) {
        (void)strobe(SIDLE);
        return err;
    }

    // 1) the first byte of the FIFO is the payload length (variable packet length mode)
    err = _waitRxFifoBytes(1, timeoutMs);
    if (err != ESP_OK) {
        (void)strobe(SIDLE);
        return err;
    }

    uint8_t length = 0;
    err = readBurst(RXFIFO, &length, 1);
    if (err != ESP_OK) {
        (void)strobe(SIDLE);
        return err;
    }
    if (length == 0 || length > kFifoSize) {
        ESP_LOGW(TAG, "invalid RX length %u, flushing", static_cast<unsigned>(length));
        (void)strobe(SIDLE);
        (void)strobe(SFRX);
        return ESP_ERR_INVALID_SIZE;
    }

    // 2) wait for the whole payload
    err = _waitRxFifoBytes(length, timeoutMs);
    if (err != ESP_OK) {
        (void)strobe(SIDLE);
        return err;
    }

    // 3) read the payload
    const size_t toRead = (static_cast<size_t>(length) <= maxLen) ? static_cast<size_t>(length) : maxLen;
    err = readBurst(RXFIFO, buffer, toRead);
    if (err != ESP_OK) {
        (void)strobe(SIDLE);
        return err;
    }

    // 4) always end in IDLE with an empty FIFO so an APPEND_STATUS byte cannot leak
    const esp_err_t idleErr = strobe(SIDLE);
    const esp_err_t flushErr = strobe(SFRX);
    if (idleErr != ESP_OK) {
        return idleErr;
    }
    if (flushErr != ESP_OK) {
        return flushErr;
    }

    received = toRead;
    if (static_cast<size_t>(length) > maxLen) {
        ESP_LOGW(TAG, "packet of %u bytes truncated to %u",
                 static_cast<unsigned>(length), static_cast<unsigned>(maxLen));
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

// -------------------------------------------------------------------------
// ESPHome cc1101 profile (register image + TX/RX state machine)
// -------------------------------------------------------------------------

esp_err_t Cc1101::loadRadioProfile(/*const RadioConfig& config*/)
{
    Cc1101::RadioConfig config {};
    config.frequencyHz       = static_cast<uint32_t>(CONFIG_CC1101_FREQUENCY_HZ);
    config.outputPowerDbm    = static_cast<float>(CONFIG_CC1101_OUTPUT_POWER_DBM);
    config.symbolRateBaud    = static_cast<float>(CONFIG_CC1101_SYMBOL_RATE_BAUD);
    config.filterBandwidthHz = static_cast<float>(CONFIG_CC1101_FILTER_BANDWIDTH_HZ);
    config.ifFrequencyHz     = static_cast<float>(CONFIG_CC1101_IF_FREQUENCY_HZ);
    config.modulation        = static_cast<modulation_t>(CONFIG_CC1101_MODULATION_MODE);
#ifdef CONFIG_CC1101_DC_BLOCKING_FILTER
    config.dcBlockingFilter  = true;
#else
    config.dcBlockingFilter  = false;
#endif

    // Ranges are the ESPHome schema validators (cc1101/__init__.py CONFIG_MAP): a value that
    // passes here produces the same register image ESPHome would generate for that config.
    if ((config.frequencyHz < kMinFrequencyHz) || (config.frequencyHz > kMaxFrequencyHz)) {
        ESP_LOGE(TAG, "frequency %u Hz out of the ESPHome range (%u - %u Hz)",
                 static_cast<unsigned>(config.frequencyHz),
                 static_cast<unsigned>(kMinFrequencyHz),
                 static_cast<unsigned>(kMaxFrequencyHz));
        return ESP_ERR_INVALID_ARG;
    }
    if ((config.outputPowerDbm < kMinOutputPowerDbm) || (config.outputPowerDbm > kMaxOutputPowerDbm)) {
        ESP_LOGE(TAG, "output power %.1f dBm out of the ESPHome range (%.0f - %.0f dBm)",
                 static_cast<double>(config.outputPowerDbm),
                 static_cast<double>(kMinOutputPowerDbm),
                 static_cast<double>(kMaxOutputPowerDbm));
        return ESP_ERR_INVALID_ARG;
    }
    if ((config.symbolRateBaud < kMinSymbolRateBaud) || (config.symbolRateBaud > kMaxSymbolRateBaud)) {
        ESP_LOGE(TAG, "symbol rate %.1f Bd out of the ESPHome range (%.0f - %.0f Bd)",
                 static_cast<double>(config.symbolRateBaud),
                 static_cast<double>(kMinSymbolRateBaud),
                 static_cast<double>(kMaxSymbolRateBaud));
        return ESP_ERR_INVALID_ARG;
    }
    if ((config.filterBandwidthHz < static_cast<float>(kMinFilterBandwidthHz)) ||
        (config.filterBandwidthHz > static_cast<float>(kMaxFilterBandwidthHz))) {
        ESP_LOGE(TAG, "filter bandwidth %.1f kHz out of the ESPHome range (%u - %u Hz)",
                 static_cast<double>(config.filterBandwidthHz) / 1000.0,
                 static_cast<unsigned>(kMinFilterBandwidthHz),
                 static_cast<unsigned>(kMaxFilterBandwidthHz));
        return ESP_ERR_INVALID_ARG;
    }
    if ((config.ifFrequencyHz < static_cast<float>(kMinIfFrequencyHz)) ||
        (config.ifFrequencyHz > static_cast<float>(kMaxIfFrequencyHz))) {
        ESP_LOGE(TAG, "IF frequency %.1f kHz out of the ESPHome range (%u - %u Hz)",
                 static_cast<double>(config.ifFrequencyHz) / 1000.0,
                 static_cast<unsigned>(kMinIfFrequencyHz),
                 static_cast<unsigned>(kMaxIfFrequencyHz));
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t freqWord = 0;
    if (!_freqToWord(config.frequencyHz, freqWord)) {
        return ESP_ERR_INVALID_ARG;   // the range check above makes this unreachable
    }

    // ESPHome set_symbol_rate() / set_filter_bandwidth():
    //   R_DATA = (256 + DRATE_M) * 2^DRATE_E * f_XOSC / 2^28  (DRATE_E MDMCFG4[3:0], DRATE_M MDMCFG3)
    //   BW     = f_XOSC / (8 * (4 + CHANBW_M) * 2^CHANBW_E)    (CHANBW_E MDMCFG4[7:6], CHANBW_M [5:4])
    uint8_t drateE = 0;
    uint32_t drateM = 0;
    splitFloat(config.symbolRateBaud * static_cast<float>(1UL << 28) / static_cast<float>(kXoscHz),
               8, drateE, drateM);
    uint8_t chanbwE = 0;
    uint32_t chanbwM = 0;
    splitFloat(static_cast<float>(kXoscHz) / (config.filterBandwidthHz * 8.0f),
               2, chanbwE, chanbwM);

    // ESPHome set_if_frequency(): FSCTRL1.FREQ_IF = f_if * 2^10 / f_XOSC, a 5 bit field
    // (every legal value, 25 - 788 kHz -> 0 - 31, fits into it)
    const float freqIfRaw = config.ifFrequencyHz * 1024.0f / static_cast<float>(kXoscHz);
    const uint8_t freqIf = static_cast<uint8_t>(static_cast<uint32_t>(freqIfRaw) & kFreqIfMask);

    // ESPHome FREND0.PA_POWER is 1 for ASK/OOK and 0 for the other modulations
    const bool ook = (config.modulation == MOD_ASK_OOK);

    // Profile register image with the configured fields written in
    uint8_t regs[sizeof(kRadioBaseImage)] = {};
    std::memcpy(regs, kRadioBaseImage, sizeof(regs));
    regs[static_cast<size_t>(FSCTRL1)] = freqIf;
    regs[static_cast<size_t>(FREQ2)] = static_cast<uint8_t>((freqWord >> 16) & 0xFFU);
    regs[static_cast<size_t>(FREQ1)] = static_cast<uint8_t>((freqWord >> 8) & 0xFFU);
    regs[static_cast<size_t>(FREQ0)] = static_cast<uint8_t>(freqWord & 0xFFU);
    regs[static_cast<size_t>(MDMCFG4)] = static_cast<uint8_t>((chanbwE << 6) | (chanbwM << 4) | drateE);
    regs[static_cast<size_t>(MDMCFG3)] = static_cast<uint8_t>(drateM & 0xFFU);
    // MOD_FORMAT[6:4], SYNC_MODE 16/16[2:0] (ESPHome default), DEM_DCFILT_OFF[7] = filter off
    regs[static_cast<size_t>(MDMCFG2)] = static_cast<uint8_t>(
        (static_cast<uint8_t>(config.modulation) << 4) |
        static_cast<uint8_t>(SYNC_16_16) |
        (config.dcBlockingFilter ? 0x00U : kDcFilterOffMask));
    regs[static_cast<size_t>(FREND0)] = static_cast<uint8_t>(
        (regs[static_cast<size_t>(FREND0)] & static_cast<uint8_t>(~kPaPowerMask)) |
        (ook ? 0x01U : 0x00U));

    esp_err_t err = writeBurst(IOCFG2, regs, sizeof(regs));
    if (err != ESP_OK) {
        return err;
    }

    err = writeRegister(PTEST, 0x7F);
    if (err != ESP_OK) {
        return err;
    }

    const uint8_t regs2c_2e[] = { 0x88, 0x31, 0x0B };   // TEST2, TEST1, TEST0
    err = writeBurst(TEST2, regs2c_2e, sizeof(regs2c_2e));
    if (err != ESP_OK) {
        return err;
    }

    // PATABLE: ESPHome set_output_power() picks the row of the TI DN013 table of the band
    // closest to the requested power. FREND0.PA_POWER = 1 (ASK/OOK) makes the PA use
    // PATABLE[1], PA_POWER = 0 (other modulations) PATABLE[0]; the other entries stay 0,
    // like the zeroed 8 byte table ESPHome writes.
    float dbm = config.outputPowerDbm;
    size_t tableCount = 0;
    const PaTableItem* table = paTableForFrequency(config.frequencyHz, tableCount);
    uint8_t paValue = kDefaultPaValue;
    if (table != nullptr) {
        paValue = PaTableItem::find(table, tableCount, dbm);
    } else {
        ESP_LOGW(TAG, "no PA table for %u Hz, keeping PATABLE byte 0x%02X",
                 static_cast<unsigned>(config.frequencyHz), static_cast<unsigned>(paValue));
    }
    uint8_t paTable[kPaTableSize] = {};
    paTable[ook ? 1U : 0U] = paValue;
    err = writePaTable(paTable, sizeof(paTable));
    if (err != ESP_OK) {
        return err;
    }

    _freqHz = config.frequencyHz;
    _outputPowerDbm = dbm;

    // Log the registers as really programmed (the quantised, not the requested, values)
    const double symbolRate = ((256.0 + static_cast<double>(drateM)) *
                               static_cast<double>(1UL << drateE) * static_cast<double>(kXoscHz)) /
                              268435456.0;   // 2^28
    const double bandwidth = static_cast<double>(kXoscHz) /
                             (8.0 * (4.0 + static_cast<double>(chanbwM)) *
                              static_cast<double>(1UL << chanbwE));
    ESP_LOGI(TAG, "Radio profile: %.3f MHz, %s, %.1f Bd (DRATE_E %u, DRATE_M %u), "
                  "%.1f kHz (CHANBW_E %u, CHANBW_M %u), IF %.1f kHz (FSCTRL1 0x%02X), "
                  "SYNC 16/16, DC filter %s, output %.1f dBm (PATABLE[%u]=0x%02X)",
             static_cast<double>(config.frequencyHz) / 1000000.0,
             modulationName(config.modulation),
             symbolRate, static_cast<unsigned>(drateE), static_cast<unsigned>(drateM),
             bandwidth / 1000.0, static_cast<unsigned>(chanbwE), static_cast<unsigned>(chanbwM),
             static_cast<double>(config.ifFrequencyHz) / 1000.0, static_cast<unsigned>(freqIf),
             config.dcBlockingFilter ? "on" : "off",
             static_cast<double>(dbm), ook ? 1U : 0U, static_cast<unsigned>(paValue));
    return ESP_OK;
}

float Cc1101::getOutputPower() const
{
    return _outputPowerDbm;
}

esp_err_t Cc1101::_enterIdle()
{
    const esp_err_t err = strobe(SIDLE);
    if (err != ESP_OK) {
        return err;
    }
    if (_waitMarcState(MARC_IDLE, kStateTimeoutMs) != ESP_OK) {
        // ESPHome's enter_idle_() only warns and goes on
        ESP_LOGW(TAG, "failed to enter IDLE state");
    }
    return ESP_OK;
}

esp_err_t Cc1101::_enterCalibrated(marcstate_t target, strobe_t cmd)
{
    // The PLL has to be recalibrated until the lock is achieved (ESPHome enter_calibrated_)
    for (uint8_t retries = kPllLockRetries; retries > 0; --retries) {
        const esp_err_t err = strobe(cmd);
        if (err != ESP_OK) {
            return err;
        }
        if (_waitMarcState(target, kStateTimeoutMs) != ESP_OK) {
            ESP_LOGW(TAG, "MARCSTATE 0x%02X not reached after strobe 0x%02X",
                     static_cast<unsigned>(target), static_cast<unsigned>(cmd));
            return ESP_ERR_TIMEOUT;
        }
        uint8_t fscal1 = 0;
        const esp_err_t readErr = readRegister(FSCAL1, fscal1);
        if (readErr != ESP_OK) {
            return readErr;
        }
        if (fscal1 != kFscal1NotLocked) {
            return ESP_OK;
        }
        ESP_LOGW(TAG, "PLL lock failed, retrying calibration");
        (void)_enterIdle();
    }
    ESP_LOGE(TAG, "PLL lock failed after %u retries", static_cast<unsigned>(kPllLockRetries));
    return ESP_FAIL;
}

esp_err_t Cc1101::beginTx()
{
    // The CC1101 reads serial data on GDO0 in TX state: switch the output driver on.
    // gpio_output_enable() must not be used here: it calls gpio_hal_matrix_out_default()
    // and would cut the RMT TX signal off the pad, so only the output enable bit is set
    // (the same way ESPHome's begin_tx() does it).
    if (_gdo0Pin != GPIO_NUM_NC) {
        gpio_hal_output_enable(&s_gpioHal, static_cast<uint32_t>(_gdo0Pin));
    }
    // IDLE first: bypasses the CCA and makes FS_AUTOCAL calibrate
    esp_err_t err = _enterIdle();
    if (err != ESP_OK) {
        return err;
    }
    err = _enterCalibrated(MARC_TX, STX);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "failed to enter TX state");
    }
    return err;
}

esp_err_t Cc1101::beginRx()
{
    // In RX the CC1101 drives GDO0 (serial data out): release the ESP32 output driver.
    // gpio_output_disable() keeps the GPIO matrix routing but forces the output enable
    // under control of the GPIO register and clears it, so the pad is high impedance.
    if (_gdo0Pin != GPIO_NUM_NC) {
        const esp_err_t err = gpio_output_disable(_gdo0Pin);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "GDO0 GPIO%d output disable failed: %s", static_cast<int>(_gdo0Pin),
                     esp_err_to_name(err));
            return err;
        }
    }
    esp_err_t err = _enterIdle();
    if (err != ESP_OK) {
        return err;
    }
    err = _enterCalibrated(MARC_RX, SRX);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "failed to enter RX state");
    }
    return err;
}

// -------------------------------------------------------------------------
// Raw OOK transmit: RMT TX channel on GDO0 (ESPHome remote_transmitter)
// -------------------------------------------------------------------------

esp_err_t Cc1101::startRawTx()
{
    _gdo0Pin = static_cast<gpio_num_t>(CONFIG_CC1101_PIN_GDO0);
    if (_rmtTx != nullptr) {
        ESP_LOGW(TAG, "RMT TX already started");
        return ESP_ERR_INVALID_STATE;
    }

    rmt_tx_channel_config_t cfg = {};
    cfg.gpio_num = _gdo0Pin;
    cfg.clk_src = RMT_CLK_SRC_DEFAULT;
    cfg.resolution_hz = kRmtResolutionHz;     // 1 us per tick, like ESPHome
    cfg.mem_block_symbols = kRmtTxSymbols;    // ESP32-C6 default used by ESPHome (48)
    cfg.trans_queue_depth = 1;
    cfg.intr_priority = 0;
    cfg.flags.invert_out = 0;
    cfg.flags.with_dma = 0;
    cfg.flags.init_level = 0;                 // idle low
    esp_err_t err = rmt_new_tx_channel(&cfg, &_rmtTx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT TX channel creation failed: %s", esp_err_to_name(err));
        _rmtTx = nullptr;
        return err;
    }

    rmt_copy_encoder_config_t encCfg = {};
    err = rmt_new_copy_encoder(&encCfg, &_rmtTxEnc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT copy encoder creation failed: %s", esp_err_to_name(err));
        (void)rmt_del_channel(_rmtTx);
        _rmtTx = nullptr;
        return err;
    }

    err = rmt_enable(_rmtTx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT TX enable failed: %s", esp_err_to_name(err));
        (void)rmt_del_encoder(_rmtTxEnc);
        _rmtTxEnc = nullptr;
        (void)rmt_del_channel(_rmtTx);
        _rmtTx = nullptr;
        return err;
    }

    // rmt_new_tx_channel() routed the signal and enabled the pad output driver: release it
    // again, the ESP32 has to leave GDO0 to the CC1101 while the radio is in RX (beginRx()).
    const esp_err_t oeErr = gpio_output_disable(_gdo0Pin);
    if (oeErr != ESP_OK) {
        ESP_LOGW(TAG, "GDO0 GPIO%d output disable failed: %s", static_cast<int>(_gdo0Pin),
                 esp_err_to_name(oeErr));
    }

    ESP_LOGI(TAG, "RMT TX started on GPIO%d (%zu symbols per block)", static_cast<int>(_gdo0Pin),
             kRmtTxSymbols);
    return ESP_OK;
}

void Cc1101::_releaseRawTx()
{
    if (_rmtTx != nullptr) {
        const esp_err_t err = rmt_disable(_rmtTx);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "RMT TX disable failed: %s", esp_err_to_name(err));
        }
    }
    if (_rmtTxEnc != nullptr) {
        const esp_err_t err = rmt_del_encoder(_rmtTxEnc);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "RMT encoder delete failed: %s", esp_err_to_name(err));
        }
        _rmtTxEnc = nullptr;
    }
    if (_rmtTx != nullptr) {
        const esp_err_t err = rmt_del_channel(_rmtTx);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "RMT TX delete failed: %s", esp_err_to_name(err));
        }
        _rmtTx = nullptr;
    }
    _gdo0Pin = GPIO_NUM_NC;
}

esp_err_t Cc1101::transmitRaw(const std::vector<int32_t>& timings)
{
    if (_rmtTx == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (timings.empty()) {
        return ESP_ERR_INVALID_ARG;
    }

    // One RMT symbol carries two durations: level0/duration0 then level1/duration1. Marks
    // are positive (GDO0 high), spaces negative; entries above 15 bit are split, as ESPHome
    // does in remote_transmitter.
    (void)std::memset(_rmtTxSym, 0, sizeof(_rmtTxSym));
    size_t half = 0;
    for (int32_t value : timings) {
        const bool level = (value >= 0);
        uint32_t duration = level ? static_cast<uint32_t>(value) : static_cast<uint32_t>(-value);
        if (duration == 0) {
            continue;
        }
        do {
            const uint32_t chunk = (duration > kRmtMaxDurationUs) ? kRmtMaxDurationUs : duration;
            duration -= chunk;
            const size_t index = half / 2U;
            if (index >= kMaxRmtTxSymbols) {
                ESP_LOGE(TAG, "raw timings need more than %zu RMT symbols",
                         static_cast<size_t>(kMaxRmtTxSymbols));
                return ESP_ERR_INVALID_SIZE;
            }
            rmt_symbol_word_t& symbol = _rmtTxSym[index];
            if ((half % 2U) == 0U) {
                symbol.level0 = level ? 1U : 0U;
                symbol.duration0 = static_cast<uint16_t>(chunk);
            } else {
                symbol.level1 = level ? 1U : 0U;
                symbol.duration1 = static_cast<uint16_t>(chunk);
            }
            ++half;
        } while (duration != 0);
    }
    if (half == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t symbols = (half + 1U) / 2U;
    rmt_transmit_config_t txCfg = {};
    txCfg.loop_count = 0;          // transmit once
    txCfg.flags.eot_level = 0;     // GDO0 low after the last symbol
    esp_err_t err = rmt_transmit(_rmtTx, _rmtTxEnc, _rmtTxSym,
                                 symbols * sizeof(rmt_symbol_word_t), &txCfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_transmit failed: %s", esp_err_to_name(err));
        return err;
    }
    err = rmt_tx_wait_all_done(_rmtTx, -1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_tx_wait_all_done failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGD(TAG, "raw TX done: %zu timings, %zu RMT symbols",
             static_cast<size_t>(timings.size()), symbols);
    return ESP_OK;
}

esp_err_t Cc1101::sendRawOok(const std::vector<int32_t>& timings)
{
    esp_err_t err = beginTx();
    if (err != ESP_OK) {
        (void)beginRx();
        return err;
    }
    err = transmitRaw(timings);
    const esp_err_t rxErr = beginRx();
    if (err != ESP_OK) {
        return err;
    }
    return rxErr;
}

// -------------------------------------------------------------------------
// Raw OOK receive: RMT RX channel on GDO2 (ESPHome remote_receiver)
// -------------------------------------------------------------------------

bool IRAM_ATTR Cc1101::_rmtRxDoneIsr(rmt_channel_handle_t chan,
                                     const rmt_rx_done_event_data_t* edata, void* arg)
{
    // ISR context: snapshot the symbols, re-arm the channel, wake the RX task.
    auto* self = static_cast<Cc1101*>(arg);
    if ((self == nullptr) || (chan == nullptr) || (edata == nullptr)) {
        return false;
    }

    size_t count = edata->num_symbols;
    if (count > kRmtRxSymbols) {
        count = kRmtRxSymbols;
    }
    bool stored = false;
    if (count > 0U) {
        portENTER_CRITICAL_ISR(&self->_rxMux);
        {
            // Newest frame wins: an unconsumed earlier frame is replaced and reported.
            if (self->_rmtRxReadyCount != 0U) {
                self->_rmtRxOverflow = true;
            }
            std::memcpy(self->_rmtRxReady, edata->received_symbols,
                        count * sizeof(rmt_symbol_word_t));
            self->_rmtRxReadyCount = count;
        }
        portEXIT_CRITICAL_ISR(&self->_rxMux);
        stored = true;
    }

    // Re-arm at once: the next frame (or the next part of this press) must not be missed.
    if (rmt_receive(chan, self->_rmtRxHw, sizeof(self->_rmtRxHw), &self->_rmtRxCfg) != ESP_OK) {
        self->_rmtRxError = true;
    }

    BaseType_t woken = pdFALSE;
    if (stored && (self->_rxTaskHandle != nullptr)) {
        vTaskNotifyGiveFromISR(self->_rxTaskHandle, &woken);
    }
    return woken == pdTRUE;
}

esp_err_t Cc1101::startRawRx( uint32_t filterUs, uint32_t idleUs)
{
    if ( (filterUs == 0U) || (idleUs == 0U)) {
        ESP_LOGE(TAG, "invalid raw RX parameters");
        return ESP_ERR_INVALID_ARG;
    }
    if ((_rmtRx != nullptr) || (_rxTaskHandle != nullptr)) {
        ESP_LOGW(TAG, "raw RX already started");
        return ESP_ERR_INVALID_STATE;
    }

    rmt_rx_channel_config_t cfg = {};
    cfg.gpio_num = static_cast<gpio_num_t>(CONFIG_CC1101_PIN_GDO2);
    cfg.clk_src = RMT_CLK_SRC_DEFAULT;
    cfg.resolution_hz = kRmtResolutionHz;     // 1 us per tick, like ESPHome
    cfg.mem_block_symbols = kRmtRxSymbols;    // 96 = 2 x 48 words (ESP32-C6 default)
    cfg.intr_priority = 0;
    cfg.flags.invert_in = 0;
    cfg.flags.with_dma = 0;
    esp_err_t err = rmt_new_rx_channel(&cfg, &_rmtRx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT RX channel creation failed: %s", esp_err_to_name(err));
        _rmtRx = nullptr;
        return err;
    }

    err = rmt_enable(_rmtRx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT RX enable failed: %s", esp_err_to_name(err));
        (void)rmt_del_channel(_rmtRx);
        _rmtRx = nullptr;
        return err;
    }

    _rxFilterUs = filterUs;
    _rxIdleUs = idleUs;
    _rmtRxReadyCount = 0;
    _rmtRxOverflow = false;
    _rmtRxError = false;
    _rawFrames = 0;

    // Hardware range check of the ESPHome receiver: `filter:` and `idle:`.
    // The RX glitch filter counter is clocked by the RMT source clock (RMT_CLK_SRC_DEFAULT
    // = PLL_F80M, 80 MHz on the ESP32-C6) and is 8 bit wide, so IDF rejects anything above
    // 255 ticks (3187 ns). ESPHome clamps the same way and applies the real 150 us filter
    // in software in decode_rmt_(), which is what _handleRawFrame() ports here.
    // Note: IDF's rmt_rx.c asks for SOC_MOD_CLK_APB there, which does not exist in the
    // ESP32-C6 clock tree (the query fails and the driver keeps the RMT source clock), so
    // the source clock is what we query. `idle` is a 15 bit counter at kRmtResolutionHz
    // (32.7 ms max), so 10 ms fits as is.
    uint32_t filterClockHz = 0;
    const esp_err_t clkErr =
        esp_clk_tree_src_get_freq_hz(static_cast<soc_module_clk_t>(RMT_CLK_SRC_DEFAULT),
                                     ESP_CLK_TREE_SRC_FREQ_PRECISION_CACHED, &filterClockHz);
    uint32_t filterNs = filterUs * 1000U;
    if ((clkErr == ESP_OK) && (filterClockHz > 0U)) {
        const uint32_t maxFilterNs =
            static_cast<uint32_t>((static_cast<uint64_t>(kRmtMaxFilterTicks) * 1000000000ULL) /
                                  filterClockHz);
        if (filterNs > maxFilterNs) {
            filterNs = maxFilterNs;
        }
    } else {
        // Unknown filter clock: leave the hardware filter off, the 150 us software filter
        // in _handleRawFrame() still conditions the signal.
        ESP_LOGW(TAG, "RMT clock query failed: %s, hardware filter disabled",
                 esp_err_to_name(clkErr));
        filterNs = 0U;
    }
    _rmtRxCfg = {};
    _rmtRxCfg.signal_range_min_ns = filterNs;
    _rmtRxCfg.signal_range_max_ns = idleUs * 1000U;

    rmt_rx_event_callbacks_t cbs = {};
    cbs.on_recv_done = &Cc1101::_rmtRxDoneIsr;
    err = rmt_rx_register_event_callbacks(_rmtRx, &cbs, this);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RMT RX callback registration failed: %s", esp_err_to_name(err));
        (void)rmt_disable(_rmtRx);
        (void)rmt_del_channel(_rmtRx);
        _rmtRx = nullptr;
        return err;
    }

    if (xTaskCreate(&Cc1101::_rxTaskEntry, "cc1101Rx", kRxTaskStack, this,
                    kRxTaskPrio, &_rxTaskHandle) != pdPASS) {
        _rxTaskHandle = nullptr;
        ESP_LOGE(TAG, "RX task creation failed");
        rmt_rx_event_callbacks_t none = {};
        (void)rmt_rx_register_event_callbacks(_rmtRx, &none, nullptr);
        (void)rmt_disable(_rmtRx);
        (void)rmt_del_channel(_rmtRx);
        _rmtRx = nullptr;
        return ESP_ERR_NO_MEM;
    }

    err = rmt_receive(_rmtRx, _rmtRxHw, sizeof(_rmtRxHw), &_rmtRxCfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "rmt_receive failed: %s", esp_err_to_name(err));
        _rmtRxReadyCount = 0;   // nothing was received, so stopRawRx() has nothing to flush
        (void)stopRawRx();
        return err;
    }

    ESP_LOGI(TAG, "RMT RX started on GPIO%d (filter %u us, hw %u ns, idle %u us, %zu symbols)",
             static_cast<int>(cfg.gpio_num), static_cast<unsigned>(filterUs),
             static_cast<unsigned>(filterNs), static_cast<unsigned>(idleUs), kRmtRxSymbols);
    return ESP_OK;
}

esp_err_t Cc1101::stopRawRx()
{
    // Detach the ISR and the channel before the task goes away: the ISR must not notify
    // (or re-arm) once the task handle is gone.
    if (_rmtRx != nullptr) {
        rmt_rx_event_callbacks_t none = {};
        const esp_err_t cbErr = rmt_rx_register_event_callbacks(_rmtRx, &none, nullptr);
        if (cbErr != ESP_OK) {
            ESP_LOGW(TAG, "RMT RX callback removal failed: %s", esp_err_to_name(cbErr));
        }
        const esp_err_t disErr = rmt_disable(_rmtRx);
        if (disErr != ESP_OK) {
            ESP_LOGW(TAG, "RMT RX disable failed: %s", esp_err_to_name(disErr));
        }
        const esp_err_t delErr = rmt_del_channel(_rmtRx);
        if (delErr != ESP_OK) {
            ESP_LOGW(TAG, "RMT RX delete failed: %s", esp_err_to_name(delErr));
        }
        _rmtRx = nullptr;
    }

    if (_rxTaskHandle != nullptr) {
        const TaskHandle_t task = _rxTaskHandle;
        _rxTaskHandle = nullptr;
        if (task == xTaskGetCurrentTaskHandle()) {
            vTaskDelete(nullptr);   // called from the RX task itself
        } else {
            vTaskDelete(task);
        }
    }
    return ESP_OK;
}

void Cc1101::_rxTaskEntry(void* arg)
{
    static_cast<Cc1101*>(arg)->_rxTask();
}

void Cc1101::_rxTask()
{
    TickType_t lastStatus = xTaskGetTickCount();
    for (;;) {
        // The done ISR notifies this task once per RMT RX job (up to kRmtRxSymbols symbols)
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kStatusPeriodMs)) > 0U) {
            _handleRawFrame();
            continue;   // keep draining while frames arrive, the status line waits
        }
        const TickType_t now = xTaskGetTickCount();
        if ((now - lastStatus) >= pdMS_TO_TICKS(kStatusPeriodMs)) {
            lastStatus = now;
            _logRxStatus();
        }
    }
}

void Cc1101::_handleRawFrame()
{
    rmt_symbol_word_t raw[kRmtRxSymbols] = {};
    size_t count = 0;
    bool overflow = false;
    bool armError = false;

    // The ISR may overwrite _rmtRxReady as soon as the critical section is left, so the
    // snapshot is taken and the buffer released in one go.
    portENTER_CRITICAL(&_rxMux);
    {
        count = _rmtRxReadyCount;
        overflow = _rmtRxOverflow;
        armError = _rmtRxError;
        if (count > kRmtRxSymbols) {
            count = kRmtRxSymbols;
        }
        if (count > 0U) {
            std::memcpy(raw, _rmtRxReady, count * sizeof(rmt_symbol_word_t));
            _rmtRxReadyCount = 0;
        }
        _rmtRxOverflow = false;
        _rmtRxError = false;
    }
    portEXIT_CRITICAL(&_rxMux);

    if (overflow) {
        ESP_LOGW(TAG, "RX raw buffer overflow, a frame was dropped");
    }
    if (armError) {
        ESP_LOGW(TAG, "rmt_receive re-arm failed in the ISR");
    }
    if (count == 0U) {
        return;
    }

    // ESPHome remote_receiver decode_rmt_(): merge equal levels and segments shorter than
    // the glitch filter, drop what stays below the filter, stop at the first duration 0.
    // The capture is split into frames at every long space (CONFIG_CC1101_RX_FRAME_GAP_US).
    const uint32_t filterUs = _rxFilterUs;
    std::vector<int32_t> timings;
    timings.reserve((count * 2U) + 1U);
    auto push = [&timings](bool level, uint32_t lengthUs) {
        timings.push_back(level ? static_cast<int32_t>(lengthUs)
                                : -static_cast<int32_t>(lengthUs));
    };

    bool previousLevel = false;
    bool idleLevel = false;
    uint32_t previousLength = 0;
    bool endOfFrame = false;
    for (size_t i = 0U; (i < count) && !endOfFrame; ++i) {
        const uint32_t durations[2] = { raw[i].duration0, raw[i].duration1 };
        const bool levels[2] = { raw[i].level0 != 0U, raw[i].level1 != 0U };
        for (size_t half = 0U; half < 2U; ++half) {
            if (durations[half] == 0U) {
                endOfFrame = true;   // EOF marker appended by the RMT driver
                break;
            }
            if ((levels[half] == previousLevel) || (durations[half] < filterUs)) {
                previousLength += durations[half];
            } else {
                if (previousLength >= filterUs) {
                    push(previousLevel, previousLength);
                }
                previousLevel = levels[half];
                previousLength = durations[half];
            }
            idleLevel = !levels[half];
        }
    }
    if ((previousLength >= filterUs) && (previousLevel != idleLevel)) {
        push(previousLevel, previousLength);
    }
    if (timings.empty()) {
        return;
    }

    // A space (carrier off) at least CONFIG_CC1101_RX_FRAME_GAP_US long is a frame
    // delimiter: each frame is the data between two delimiters, closed by the +/-idle
    // terminator ESPHome appends (the level opposite to the last pulse), then logged and
    // handed to the registered callback on its own.
    const uint32_t gapUs = static_cast<uint32_t>(CONFIG_CC1101_RX_FRAME_GAP_US);
    std::vector<int32_t> frame;
    frame.reserve(timings.size());
    size_t frames = 0U;

    auto emitFrame = [this, &frame, &frames]() {
        if (frame.size() < 2U) {
            frame.clear();   // nothing (or noise) between two delimiters
            return;
        }
        const bool lastIsMark = frame.back() > 0;
        frame.push_back(lastIsMark ? -static_cast<int32_t>(_rxIdleUs)
                                   : static_cast<int32_t>(_rxIdleUs));
        frames = frames + 1U;
        _rawFrames = _rawFrames + 1U;

#ifdef CONFIG_CC1101_PRINT_RAW_TIMINGS
        logRawTimings(frame);
#endif

        if (_rawCallback) {
            _rawCallback(frame);
        }
        frame.clear();
    };

    for (const int32_t value : timings) {
        const bool isGap = (value < 0) && (static_cast<uint32_t>(-value) >= gapUs);
        if (isGap) {
            emitFrame();   // close the frame; the delimiter itself is not part of it
        } else {
            frame.push_back(value);
        }
    }
    emitFrame();   // trailing chunk when the capture does not end with a delimiter

    ESP_LOGD(TAG, "RX capture: %zu symbols, %zu timings, %zu frames",
             static_cast<size_t>(count), timings.size(), frames);
}

void Cc1101::_logRxStatus()
{
    const uint8_t marc = getMarcState();          // MARCSTATE.MARC_STATE (0x0D = RX)
    // With MDMCFG2.SYNC_MODE = 16/16 (the radio profile) a false sync match freezes the
    // RSSI register until RX is re-entered, so RSSI is only a rough indicator here.
    ESP_LOGV(TAG, "RX status: MARCSTATE=0x%02X RSSI=%d dBm raw-frames=%u",
             static_cast<unsigned>(marc), static_cast<int>(getRssiDbm()),
             static_cast<unsigned>(_rawFrames));
    _rawFrames = 0;
}
