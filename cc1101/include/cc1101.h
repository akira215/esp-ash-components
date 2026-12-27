/*
  cc1101
  Project: mqttFan (CasaFan 433.92 MHz bridge)
  License: GNU GENERAL PUBLIC LICENSE Version 3, 29 June 2007
  Author: Akira Shimahara

  SPI driver for the TI CC1101 sub-1 GHz transceiver, written for ESP-IDF v6.0.3
  (driver/spi_master.h + driver/gpio.h only, no legacy driver header).
*/
#pragma once

#include <cstddef>
#include <cstdint>

#include <vector>
#include <functional>

#include "driver/gpio.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/// @brief Driver for the CC1101 transceiver (IC1 of the mqttFan board).
///
/// Wiring taken from PCB/mqttFan_PCB.kicad_pcb, crystal Y1 = 26 MHz:
///   SCLK  IC1.1  <- GPIO6  (FSPICLK)     SO   IC1.2  -> GPIO2  (FSPIQ / MISO)
///   CSN   IC1.7  <- GPIO16 (manual CS)   SI   IC1.20 <- GPIO7  (FSPID / MOSI)
///   GDO0  IC1.6  <> GPIO4  (TX: RMT TX -> serial data in, RX: serial data out)
///   GDO2  IC1.3  -> GPIO5  (RX: serial data out -> RMT RX)
///
/// Async serial mode (PKTCTRL0.PKT_FORMAT = 3): the demodulated stream is on GDO2 in RX,
/// the transmit stream is keyed into GDO0 while the chip is in TX state. This is exactly
/// the arrangement of the ESPHome prototype (remote_transmitter on GDO0, remote_receiver
/// on GDO2), see loadRadioProfile(), beginTx()/beginRx() and startRawRx()/startRawTx().
///
/// @note SPI mode 0, max 6.5 MHz in burst access (10 MHz for single access).
///       CSn is driven by software because a CC1101 burst must keep it low.
///
/// Example (433.92 MHz, ASK/OOK, variable length packets):
/// @code
///   Cc1101 cc(SPI2_HOST, GPIO_NUM_6, GPIO_NUM_7, GPIO_NUM_2, GPIO_NUM_16);
///   ESP_ERROR_CHECK(cc.init());
///   ESP_ERROR_CHECK(cc.setFrequency(433920000));
///   ESP_ERROR_CHECK(cc.setModulation(Cc1101::MOD_ASK_OOK));
///   ESP_ERROR_CHECK(cc.setDataRate(4800));
///   ESP_ERROR_CHECK(cc.setSyncWord(0xD391));
///   ESP_ERROR_CHECK(cc.writeRegister(Cc1101::PKTCTRL0, 0x01)); // variable length, no CRC, no whitening
///   const uint8_t paTable[2] = { 0x00, 0x8E };                // off / +0.4 dBm (datasheet, 433 MHz)
///   ESP_ERROR_CHECK(cc.writePaTable(paTable, sizeof(paTable)));
///   ESP_ERROR_CHECK(cc.setPaPower(1));                        // FREND0.PA_POWER, OOK shaping
///   ESP_ERROR_CHECK(cc.transmit(payload, sizeof(payload)));
/// @endcode
class Cc1101
{

public:
    /// @brief Configuration register map (datasheet section 10, 0x00 - 0x2E)
    typedef enum : uint8_t
    {
        IOCFG2 = 0x00, IOCFG1 = 0x01, IOCFG0 = 0x02, FIFOTHR = 0x03,
        SYNC1 = 0x04, SYNC0 = 0x05, PKTLEN = 0x06, PKTCTRL1 = 0x07,
        PKTCTRL0 = 0x08, ADDR = 0x09, CHANNR = 0x0A, FSCTRL1 = 0x0B,
        FSCTRL0 = 0x0C, FREQ2 = 0x0D, FREQ1 = 0x0E, FREQ0 = 0x0F,
        MDMCFG4 = 0x10, MDMCFG3 = 0x11, MDMCFG2 = 0x12, MDMCFG1 = 0x13,
        MDMCFG0 = 0x14, DEVIATN = 0x15, MCSM2 = 0x16, MCSM1 = 0x17,
        MCSM0 = 0x18, FOCCFG = 0x19, BSCFG = 0x1A, AGCCTRL2 = 0x1B,
        AGCCTRL1 = 0x1C, AGCCTRL0 = 0x1D, WOREVT1 = 0x1E, WOREVT0 = 0x1F,
        WORCTRL = 0x20, FREND1 = 0x21, FREND0 = 0x22, FSCAL3 = 0x23,
        FSCAL2 = 0x24, FSCAL1 = 0x25, FSCAL0 = 0x26, RCCTRL1 = 0x27,
        RCCTRL0 = 0x28, FSTEST = 0x29, PTEST = 0x2A, AGCTEST = 0x2B,
        TEST2 = 0x2C, TEST1 = 0x2D, TEST0 = 0x2E,
        PATABLE = 0x3E, ///< PA table, burst write only (8 bytes)
        TXFIFO = 0x3F,  ///< TX FIFO, write only (64 bytes)
        RXFIFO = 0x3F   ///< RX FIFO, read only (64 bytes)
    } reg_t;

    /// @brief Command strobes (single header byte, burst bit = 0)
    typedef enum : uint8_t
    {
        SRES = 0x30,    ///< Reset chip
        SFSTXON = 0x31, ///< Enable and calibrate frequency synthesizer
        SXOFF = 0x32,   ///< Turn off crystal oscillator
        SCAL = 0x33,    ///< Calibrate synthesizer and synthesize RX/TX frequency
        SRX = 0x34,     ///< Enable RX
        STX = 0x35,     ///< Enable TX
        SIDLE = 0x36,   ///< Exit RX/TX
        SWOR = 0x38,    ///< Start wake on radio
        SPWD = 0x39,    ///< Enter power down when CSn goes high
        SFRX = 0x3A,    ///< Flush the RX FIFO
        SFTX = 0x3B,    ///< Flush the TX FIFO
        SWORRST = 0x3C, ///< Reset wake on radio timer
        SNOP = 0x3D     ///< No operation
    } strobe_t;

    /// @brief Status registers (read only, burst bit set: header = 0xC0 | address)
    typedef enum : uint8_t
    {
        PARTNUM = 0x30,  ///< 0x00 on a CC1101
        VERSION = 0x31,  ///< 0x14 on a CC1101
        FREQEST = 0x32,  ///< Frequency offset estimate
        LQI = 0x33,      ///< Link quality indicator
        RSSI = 0x34,     ///< Received signal strength
        MARCSTATE = 0x35,        ///< Main radio control state machine state
        WORTIME1 = 0x36,         ///< High byte of WOR timer
        WORTIME0 = 0x37,         ///< Low byte of WOR timer
        PKTSTATUS = 0x38,        ///< Packet status (CRC_OK, SFD, GDO0/2...)
        VCO_VC_DAC = 0x39,       ///< PLL calibration value
        TXBYTES = 0x3A,          ///< TXFIFO_UNDERFLOW + bytes in TX FIFO
        RXBYTES = 0x3B,          ///< RXFIFO_OVERFLOW + bytes in RX FIFO
        RCCTRL1_STATUS = 0x3C,   ///< Last RC oscillator calibration result
        RCCTRL0_STATUS = 0x3D    ///< Last RC oscillator calibration result
    } status_t;

    /// @brief Modulation format (MDMCFG2.MOD_FORMAT)
    typedef enum : uint8_t
    {
        MOD_2FSK = 0,
        MOD_GFSK = 1,
        MOD_ASK_OOK = 3,
        MOD_4FSK = 4,
        MOD_MSK = 7
    } modulation_t;

    /// @brief Sync word qualifier mode (MDMCFG2.SYNC_MODE)
    typedef enum : uint8_t
    {
        SYNC_NONE = 0,      ///< no preamble / sync: the RX FIFO is filled immediately
        SYNC_15_16 = 1,     ///< 15 of 16 sync word bits detected
        SYNC_16_16 = 2,     ///< 16 of 16 sync word bits detected
        SYNC_30_32 = 3,     ///< 30 of 32 sync word bits detected
        SYNC_NONE_CS = 4,   ///< no preamble / sync, carrier sense above threshold
        SYNC_15_16_CS = 5,  ///< 15/16 + carrier sense
        SYNC_16_16_CS = 6,  ///< 16/16 + carrier sense
        SYNC_30_32_CS = 7   ///< 30/32 + carrier sense
    } sync_mode_t;

    /// @brief Main radio control state machine state (MARCSTATE.MARC_STATE)
    typedef enum : uint8_t
    {
        MARC_SLEEP = 0x00,
        MARC_IDLE = 0x01,
        MARC_RX = 0x0D,
        MARC_RXFIFO_OVERFLOW = 0x11,
        MARC_TX = 0x13,
        MARC_TX_END = 0x14
    } marcstate_t;

    /// @brief GDO pin selection (IOCFG0.GDO0_CFG / IOCFG2.GDO2_CFG)
    typedef enum : uint8_t
    {
        GDO0 = 0,   ///< IC1 pin 6 -> GPIO4 on the mqttFan board
        GDO2 = 1    ///< IC1 pin 3 -> GPIO5 on the mqttFan board
    } gdo_t;

    /// @brief GDO output signal, subset of the CC1101 datasheet table 41 (SWRS061I)
    typedef enum : uint8_t
    {
        GDO_RX_FIFO_THRESHOLD = 0x00, ///< RX FIFO at or above the RX FIFO threshold
        GDO_RX_FIFO_OR_EOP    = 0x01, ///< ... or end of packet reached
        GDO_TX_FIFO_THRESHOLD = 0x02, ///< TX FIFO at or above the TX FIFO threshold
        GDO_SYNC_WORD         = 0x06, ///< sync word sent / received
        GDO_PACKET_RECEIVED   = 0x07, ///< packet received with CRC OK
        GDO_SERIAL_DATA_OUT   = 0x0D, ///< async serial mode: demodulated data out
        GDO_HIGH_Z            = 0x2E, ///< high impedance (3-state)
        GDO_HW_ZERO           = 0x2F  ///< hardwired low
    } gdo_signal_t;

    static constexpr uint8_t kPartNumber = 0x00;           ///< Expected PARTNUM
    static constexpr uint8_t kVersion = 0x14;              ///< Expected VERSION
    static constexpr uint32_t kXoscHz = 26000000;          ///< Crystal Y1 of the board
    static constexpr size_t kFifoSize = 64;                ///< TX/RX FIFO depth in bytes
    static constexpr size_t kPaTableSize = 8;              ///< PATABLE entries
    static constexpr float kRssiOffsetDbm = 74.0f;         ///< RSSI offset @433 MHz (datasheet table 31)

    /// @brief Constructor: initialises the SPI bus, the device and the CS GPIO
    /// Pins are taken from Kconfig, clockHz as well
    Cc1101();
    ~Cc1101();

    Cc1101(const Cc1101&) = delete;            // sole owner of the SPI bus and the CS pin
    Cc1101& operator=(const Cc1101&) = delete;

    // ---------------------------------------------------------------------
    // Lifecycle
    // ---------------------------------------------------------------------

    /// @brief Reset the chip then check PARTNUM/VERSION and park it in IDLE
    /// @return ESP_OK if a CC1101 answered, ESP_ERR_NOT_FOUND otherwise
    esp_err_t init();

    /// @brief Issue a SRES strobe and wait for CHIP_RDYn (SO) to go low
    esp_err_t reset();

    /// @brief Send a command strobe
    esp_err_t strobe(strobe_t cmd);

    // ---------------------------------------------------------------------
    // Raw access
    // ---------------------------------------------------------------------

    /// @brief Write a single configuration register
    esp_err_t writeRegister(reg_t reg, uint8_t value);

    /// @brief Read a single configuration register
    esp_err_t readRegister(reg_t reg, uint8_t& value);

    /// @brief Burst write (max 64 bytes) starting at reg, address auto-increments
    esp_err_t writeBurst(reg_t reg, const uint8_t* data, size_t len);

    /// @brief Burst read (max 64 bytes) starting at reg, address auto-increments
    esp_err_t readBurst(reg_t reg, uint8_t* data, size_t len);

    /// @brief Read one status register (0x30 - 0x3D, single access only)
    esp_err_t readStatus(status_t reg, uint8_t& value);

    // ---------------------------------------------------------------------
    // Identification and status
    // ---------------------------------------------------------------------

    uint8_t getPartNumber();  ///< PARTNUM, 0xFF on SPI error
    uint8_t getVersion();     ///< VERSION, 0xFF on SPI error
    uint8_t getMarcState();   ///< MARCSTATE.MARC_STATE, 0xFF on SPI error
    uint8_t getRssiRaw();     ///< Raw RSSI status register (2's complement)
    float   getRssiDbm();     ///< RSSI in dBm (offset 74 dB)
    uint8_t getLqi();         ///< Raw LQI status register
    uint8_t getTxFifoBytes(); ///< Bytes waiting in the TX FIFO, 0xFF on SPI error
    uint8_t getRxFifoBytes(); ///< Bytes waiting in the RX FIFO, 0xFF on SPI error

    // ---------------------------------------------------------------------
    // Radio configuration
    // ---------------------------------------------------------------------

    /// @brief Set the carrier frequency, chip is put in IDLE first
    /// @param freqHz frequency in Hz (e.g. 433920000)
    esp_err_t setFrequency(uint32_t freqHz);

    /// @brief Last frequency successfully programmed, 0 if never set
    uint32_t getFrequency() const;

    /// @brief Set the channel number (multiplied by the channel spacing)
    esp_err_t setChannel(uint8_t channel);

    /// @brief Set the modulation format (MDMCFG2.MOD_FORMAT)
    esp_err_t setModulation(modulation_t mod);

    /// @brief Program the closest possible symbol rate in baud
    esp_err_t setDataRate(uint32_t baudRate);

    /// @brief Program the closest possible FSK deviation in Hz
    esp_err_t setDeviation(uint32_t deviationHz);

    /// @brief Program the closest possible RX channel filter bandwidth in Hz
    esp_err_t setRxFilterBandwidth(uint32_t bandwidthHz);

    /// @brief Program the 16 bit sync word (SYNC1, SYNC0)
    esp_err_t setSyncWord(uint16_t syncWord);

    /// @brief Program the sync word qualifier mode (MDMCFG2.SYNC_MODE)
    /// @note SYNC_NONE lets the packet handler fill the RX FIFO without a sync word
    esp_err_t setSyncMode(sync_mode_t mode);

    /// @brief Enable/disable the digital DC blocking filter before the demodulator
    ///        (MDMCFG2.DEM_DCFILT_OFF)
    /// @note Disable it for OOK/ASK with long pulses: the high-pass droops the envelope
    ///       inside a mark and the slicer chops the pulse. When disabled, the IF
    ///       frequency (FSCTRL1.FREQ_IF) should be re-tuned (datasheet MDMCFG2 bit 7).
    esp_err_t setDcBlockingFilter(bool enable);

    /// @brief Program PKTLEN (used in fixed packet length mode)
    esp_err_t setPacketLength(uint8_t len);

    /// @brief Burst write the power amplifier table at 0x3E (up to 8 entries)
    esp_err_t writePaTable(const uint8_t* table, size_t len = kPaTableSize);

    /// @brief Select the PATABLE entry used by the PA (FREND0.PA_POWER), 1 for OOK
    esp_err_t setPaPower(uint8_t index);

    // ---------------------------------------------------------------------
    // FIFO and packet mode (PKT_FORMAT = FIFO)
    // ---------------------------------------------------------------------

    /// @brief Burst write to the TX FIFO (max 64 bytes)
    esp_err_t writeTxFifo(const uint8_t* data, size_t len);

    /// @brief Burst read from the RX FIFO (max 64 bytes)
    esp_err_t readRxFifo(uint8_t* data, size_t len);

    /// @brief Transmit one packet in variable length mode
    /// @param data      payload, at most 63 bytes (the length byte goes in front)
    /// @param len       payload length
    /// @param timeoutMs time allowed for the transmission, radio left in IDLE
    /// @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_TIMEOUT or a SPI error
    esp_err_t transmit(const uint8_t* data, size_t len, uint32_t timeoutMs = 1000);

    /// @brief Receive one packet in variable length mode
    /// @param buffer    destination buffer
    /// @param maxLen    size of buffer
    /// @param received  bytes copied into buffer (may be smaller than the packet)
    /// @param timeoutMs time allowed for the whole packet
    /// @return ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_SIZE if the packet was
    ///         longer than maxLen (first maxLen bytes are still returned) or a SPI error
    /// @note  The radio is left in IDLE and the RX FIFO is flushed on return, so
    ///        any byte appended by PKTCTRL1.APPEND_STATUS is discarded.
    esp_err_t receive(uint8_t* buffer, size_t maxLen, size_t& received,
                      uint32_t timeoutMs = 1000);

    // ---------------------------------------------------------------------
    // Radio profile (register image + async serial TX/RX flow)
    // ---------------------------------------------------------------------

    /// @brief Settings of the radio profile, one field per RF option
    /// @note  The default values are the ones the ESPHome cc1101 component (release
    ///        2026.12.2, esphome/components/cc1101/__init__.py CONFIG_MAP) uses, so a
    ///        default-constructed RadioConfig produces its exact register image.
    struct RadioConfig
    {
        uint32_t     frequencyHz       = 433920000;  ///< carrier frequency 300e6 - 928e6 Hz
        float        outputPowerDbm    = 10.0f;      ///< output power -30 - 11 dBm
        float        symbolRateBaud    = 5000.0f;    ///< symbol rate 600 - 500000 Bd
        float        filterBandwidthHz = 203000.0f;  ///< RX filter bandwidth 58e3 - 812e3 Hz
        float        ifFrequencyHz     = 153000.0f;  ///< IF frequency 25e3 - 788e3 Hz
        modulation_t modulation        = MOD_ASK_OOK;///< modulation format
        bool         dcBlockingFilter  = true;       ///< digital DC blocking filter
    };

    /// @brief Load the CC1101 register image of the radio profile (same image the ESPHome
    ///        cc1101 component, 2026.12.2, radio settings in sdkconfig)
    /// @return ESP_OK, ESP_ERR_INVALID_ARG when a value is outside the supported range or a
    ///         SPI error
    /// @note Burst writes 0x00 - 0x28, then PTEST (0x2A) and TEST2..TEST0 (0x2C - 0x2E);
    ///       FSTEST (0x29) and AGCTEST (0x2B) keep their reset values, like ESPHome.
    ///       The options drive: FSCTRL1 (ifFrequencyHz), FREQ2..0 (frequencyHz),
    ///       MDMCFG4/MDMCFG3 (filterBandwidthHz + symbolRateBaud), MDMCFG2 (modulation +
    ///       dcBlockingFilter, SYNC_MODE stays 16/16), FREND0.PA_POWER (1 for ASK/OOK) and
    ///       PATABLE, where the byte is picked in the TI DN013 table of the band of
    ///       frequencyHz and placed in PATABLE[1] for ASK/OOK or PATABLE[0] otherwise (see
    ///       cc1101pa.h). Every other register keeps the profile default, so the defaults
    ///       still give 433.92 MHz, ASK/OOK, 4996.3 Bd, 203.1 kHz, IF 153 kHz, SYNC 16/16,
    ///       DC filter on, +9.9 dBm.
    esp_err_t loadRadioProfile();


    /// @brief Output power in dBm really programmed by the last loadRadioProfile() (the
    ///        power of the PATABLE entry it selected)
    float getOutputPower() const;

    /// @brief GDO0 output driver on, IDLE then STX, wait for MARCSTATE = TX and retry the
    ///        calibration while FSCAL1 == 0x3F (PLL not locked): ESPHome's cc1101.begin_tx
    esp_err_t beginTx();

    /// @brief GDO0 output driver off (the CC1101 drives GDO0 in RX), IDLE then SRX, same
    ///        PLL-lock retry: ESPHome's cc1101.begin_rx
    esp_err_t beginRx();

    // ---------------------------------------------------------------------
    // Raw OOK transmit (GDO0 -> CC1101, ESPHome remote_transmitter equivalent)
    // ---------------------------------------------------------------------

    /// @brief Create the RMT TX channel on the GDO0 pin (1 MHz, 48 symbols, copy encoder)
    /// @note 48 symbols per block is the ESP32-C6 default ESPHome uses. The pin output driver
    ///       is switched off again: it is only enabled while the radio is in TX state
    ///       (beginTx()), so the CC1101 can drive GDO0 in RX without contention.
    ///       GPIO wired to GDO0 (the CC1101 serial data output in TX)
    esp_err_t startRawTx();

    /// @brief Send one raw timing vector: mark > 0, space < 0, in microseconds
    /// @note The radio must already be in TX state (beginTx()). Entries are split at
    ///       32767 us (15 bit RMT duration) and packed two per RMT symbol, like ESPHome's
    ///       remote_transmitter. A mark drives GDO0 high, a space drives it low.
    /// @return ESP_OK, ESP_ERR_INVALID_STATE (no TX channel), ESP_ERR_INVALID_SIZE (more
    ///         than kMaxRmtTxSymbols symbols) or an RMT error
    esp_err_t transmitRaw(const std::vector<int32_t>& timings);

    /// @brief beginTx() -> transmitRaw() -> beginRx(): the ESPHome on_transmit/on_complete pair
    /// @note Leaves the radio receiving again, even when the transmission failed.
    esp_err_t sendRawOok(const std::vector<int32_t>& timings);

    // ---------------------------------------------------------------------
    // Raw OOK receive (GDO2 <- CC1101, ESPHome remote_receiver equivalent)
    // ---------------------------------------------------------------------

    /// @brief Create the RMT RX channel on the GDO2 pin and start the raw capture task
    /// @param filterUs pulses shorter than this are glitches (ESPHome `filter: 150us`)
    /// @param idleUs   a level held this long ends the frame (ESPHome `idle: 10ms`)
    /// @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE if already started,
    ///         ESP_ERR_NO_MEM if the task could not be created, or an RMT error
    /// @note Mirrors ESPHome's ESP32 RMT receiver: 1 MHz resolution, kRmtRxSymbols symbols
    ///       per receive job (96 = the ESP32-C6 default), filter and idle handled by the
    ///       RMT hardware (signal_range_min_ns / max_ns). The symbol stream is converted to
    ///       signed microseconds (mark > 0, space < 0), then split into frames at every
    ///       space of at least CONFIG_CC1101_RX_FRAME_GAP_US (the delimiter is not part of
    ///       the frame). Every frame is logged as `Received Raw: ...` and handed to the
    ///       registered callback on its own, with one trailing +/-idleUs entry.
    ///       GPIO wired to GDO2 (the CC1101 serial data output in RX)
    esp_err_t startRawRx(uint32_t filterUs = kRxFilterUs,
                         uint32_t idleUs = kRxIdleUs);

    /// @brief Stop the raw capture task and release the RMT RX channel (also called by ~Cc1101)
    esp_err_t stopRawRx();

    static constexpr uint32_t kRxFilterUs     = 150;   ///< ESPHome `filter: 150us`
    static constexpr uint32_t kRxIdleUs       = 10000; ///< ESPHome `idle: 10ms`
    static constexpr size_t   kRmtRxSymbols   = 96;    ///< RMT RX buffer in symbols (2 x 48 words on ESP32-C6)
    static constexpr size_t   kMaxRmtTxSymbols = 192;  ///< 384 half symbols = 6 CasaFan frames of 64 entries

    /// @brief Register the raw timing handler called for every received frame.
    /// @param func pointer to the method ex: &Main::onRaw
    /// @param instance instance of the object for this handler (ex: this)
    /// @note the callback is invoked from the RX task context once per frame with the
    ///       signed timings of that frame (mark > 0, space < 0, one trailing +/-kRxIdleUs
    ///       entry, like ESPHome's `on_raw`). Frames are delimited by spaces of at least
    ///       CONFIG_CC1101_RX_FRAME_GAP_US, which are not part of the vector.
    ///       Register it before startRawRx().
    template<typename C>
    void registerRawCallback(void (C::* func)(const std::vector<int32_t>&), C* instance) {
        _rawCallback = [func, instance](const std::vector<int32_t>& timings) {
            (instance->*func)(timings);
        };
    }

private:
    static constexpr size_t   kMaxTransfer     = 68;       ///< 1 header + 64 FIFO bytes, 32 bit aligned
    static constexpr uint32_t kRmtResolutionHz = 1000000;  ///< 1 us per tick (ESPHome default)
    static constexpr size_t   kRmtTxSymbols    = 48;       ///< TX block size, ESP32-C6 default
    static constexpr uint32_t kRmtMaxDurationUs = 0x7FFF;  ///< 15 bit RMT duration
    static constexpr uint32_t kStateTimeoutMs  = 100;      ///< MARCSTATE wait, as in ESPHome
    static constexpr uint8_t  kPllLockRetries  = 3;        ///< ESPHome PLL_LOCK_RETRIES
    static constexpr uint8_t  kFscal1NotLocked = 0x3F;     ///< ESPHome FSCAL1_PLL_NOT_LOCKED
    static constexpr uint32_t kRmtMaxFilterTicks = 255;    ///< 8 bit RX glitch filter counter (APB clock)

    esp_err_t _transfer(size_t len);
    esp_err_t _setCs(bool asserted);
    esp_err_t _writeRegRaw(uint8_t addr, uint8_t value);
    esp_err_t _readRegRaw(uint8_t addr, uint8_t& value);
    esp_err_t _readStatusRaw(uint8_t addr, uint8_t& value);
    esp_err_t _strobeRaw(uint8_t cmd, uint8_t* statusByte = nullptr);
    esp_err_t _modifyReg(uint8_t addr, uint8_t mask, uint8_t value);
    esp_err_t _waitChipReady(uint32_t timeoutMs);
    esp_err_t _waitMarcState(marcstate_t state, uint32_t timeoutMs);
    esp_err_t _waitRxFifoBytes(size_t count, uint32_t timeoutMs);
    uint8_t _statusByte(status_t reg);

    static bool _freqToWord(uint32_t freqHz, uint32_t& word);
    esp_err_t _enterIdle();
    esp_err_t _enterCalibrated(marcstate_t target, strobe_t cmd);
    void _releaseRawTx();

    static void _rxTaskEntry(void* arg);
    void _rxTask();
    void _handleRawFrame();
    void _logRxStatus();
    static bool IRAM_ATTR _rmtRxDoneIsr(rmt_channel_handle_t chan,
                                        const rmt_rx_done_event_data_t* edata, void* arg);

    spi_host_device_t   _host {SPI2_HOST};
    spi_device_handle_t _dev  {nullptr};
    gpio_num_t          _csPin {GPIO_NUM_NC};
    gpio_num_t          _gdo0Pin {GPIO_NUM_NC};    ///< GPIO the RMT TX channel drives (GDO0)

    // Statically allocated, DMA capable scratch buffers (no heap allocation)
    alignas(4) uint8_t _txBuf[kMaxTransfer] {};
    alignas(4) uint8_t _rxBuf[kMaxTransfer] {};
    alignas(4) rmt_symbol_word_t _rmtTxSym[kMaxRmtTxSymbols] {};  ///< TX symbols, marks high

    uint32_t _freqHz {0};
    float    _outputPowerDbm {0.0f};   ///< power reached by the selected PATABLE entry

    // Raw RX: RMT fills _rmtRxHw, the done ISR snapshots it into _rmtRxReady for the task
    rmt_channel_handle_t _rmtTx {nullptr};            ///< RMT TX channel (GDO0)
    rmt_encoder_handle_t _rmtTxEnc {nullptr};         ///< copy encoder of the TX channel
    rmt_channel_handle_t _rmtRx {nullptr};            ///< RMT RX channel (GDO2)
    rmt_receive_config_t _rmtRxCfg {};                ///< filter / idle thresholds in ns
    TaskHandle_t         _rxTaskHandle {nullptr};     ///< RX task handle (also guards the ISR)
    alignas(4) rmt_symbol_word_t _rmtRxHw[kRmtRxSymbols] {};    ///< target of rmt_receive()
    alignas(4) rmt_symbol_word_t _rmtRxReady[kRmtRxSymbols] {}; ///< snapshot for the RX task
    volatile size_t      _rmtRxReadyCount {0};        ///< symbols in _rmtRxReady, 0 = empty
    volatile bool        _rmtRxOverflow {false};      ///< frame dropped while the task was behind
    volatile bool        _rmtRxError {false};         ///< rmt_receive() re-arm failed in the ISR
    uint32_t             _rxFilterUs {kRxFilterUs};   ///< glitch filter in us (150)
    uint32_t             _rxIdleUs {kRxIdleUs};       ///< idle time that ends a frame in us (10000)
    uint32_t             _rawFrames {0};              ///< raw frames dispatched in the status period
    portMUX_TYPE         _rxMux = portMUX_INITIALIZER_UNLOCKED; ///< guards _rmtRxReady
    std::function<void(const std::vector<int32_t>&)> _rawCallback {}; ///< registered by the app
};
