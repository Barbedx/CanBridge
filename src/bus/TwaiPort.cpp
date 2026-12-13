#include "TwaiPort.h"
#include <string.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <soc/twai_struct.h>
#include "../Config.h"

namespace
{
    // The IDF's own numbers (80 MHz APB, 20 quanta, sample point 80 %).
    bool timingFor(uint32_t bps, twai_timing_config_t& out)
    {
        switch (bps) {
            case 1000000: { twai_timing_config_t t = TWAI_TIMING_CONFIG_1MBITS();   out = t; return true; }
            case 500000:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_500KBITS(); out = t; return true; }
            case 250000:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_250KBITS(); out = t; return true; }
            case 125000:  { twai_timing_config_t t = TWAI_TIMING_CONFIG_125KBITS(); out = t; return true; }
            default: return false;
        }
    }

    portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

    // ESP32-S3 erratum: in listen-only mode the controller still answers an
    // error with an ACTIVE error flag (six dominant bits). The IDF's cure,
    // CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM, is off in the prebuilt
    // arduino-esp32 2.0.17 SDK, so this is that cure by hand: REC = 128 makes
    // the controller error-passive, whose flag is recessive, and the counters
    // are frozen while listening, so it stays there. REC is writable only in
    // reset mode; the controller joins the bus 11 recessive bits after leaving
    // it, so nothing is driven between twai_start() and here.
    void listenPassive()
    {
        portENTER_CRITICAL(&s_mux);
        TWAI.mode_reg.rm = 1;
        TWAI.rx_error_counter_reg.rxerr = 128;
        TWAI.mode_reg.rm = 0;
        portEXIT_CRITICAL(&s_mux);
    }
}

namespace Twai
{
    esp_err_t install(uint32_t bps, bool listenOnly)
    {
        twai_timing_config_t t;
        if (!timingFor(bps, t)) return ESP_ERR_INVALID_ARG;
        twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(
            (gpio_num_t)Conf::PIN_TWAI_TX, (gpio_num_t)Conf::PIN_TWAI_RX,
            listenOnly ? TWAI_MODE_LISTEN_ONLY : TWAI_MODE_NORMAL);
        g.tx_queue_len = Conf::TWAI_TXQ;
        g.rx_queue_len = Conf::TWAI_RXQ;
        twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();

        esp_err_t e = twai_driver_install(&g, &t, &f);
        if (e != ESP_OK) return e;
        // A floating RX (transceiver unpowered) must read recessive, not noise.
        gpio_set_pull_mode((gpio_num_t)Conf::PIN_TWAI_RX, GPIO_PULLUP_ONLY);
        e = twai_start();
        if (e != ESP_OK) twai_driver_uninstall();
        else if (listenOnly) listenPassive();
        return e;
    }

    bool uninstall()
    {
        // Fails when not running (bus-off, recovering): uninstall decides.
        twai_stop();
        return twai_driver_uninstall() == ESP_OK;
    }

    esp_err_t receive(CanFrame& f, uint32_t waitMs)
    {
        twai_message_t m;
        const esp_err_t e = twai_receive(&m, pdMS_TO_TICKS(waitMs));
        if (e != ESP_OK) return e;
        f.id = m.identifier;
        f.ext = m.extd;
        f.rtr = m.rtr;
        f.dlc = m.data_length_code > 8 ? 8 : m.data_length_code;
        const uint8_t n = f.rtr ? 0 : f.dlc;
        for (uint8_t i = 0; i < 8; ++i) f.data[i] = i < n ? m.data[i] : 0;
        return ESP_OK;
    }

    bool send(const CanFrame& f)
    {
        if (f.dlc > 8) return false;
        twai_message_t m;
        memset(&m, 0, sizeof m);     // flags 0: never SELF, never single-shot
        m.extd = f.ext ? 1 : 0;
        m.rtr = f.rtr ? 1 : 0;
        m.identifier = f.id;
        m.data_length_code = f.dlc;
        if (!f.rtr) memcpy(m.data, f.data, f.dlc);
        return twai_transmit(&m, 0) == ESP_OK;
    }

    bool status(twai_status_info_t& s) { return twai_get_status_info(&s) == ESP_OK; }

    void clearTx() { twai_clear_transmit_queue(); }

    void recover() { twai_initiate_recovery(); }
    void resume()  { twai_start(); }
}
