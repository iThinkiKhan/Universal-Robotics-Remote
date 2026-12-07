#pragma once

#include "ControllerLink.h"
#include <driver/uart.h>

namespace ControllerLink {

inline bool beginUart(uart_port_t port, int tx, int rx) {
    uart_config_t settings = {};
    settings.baud_rate = baud;
    settings.data_bits = UART_DATA_8_BITS;
    settings.parity = UART_PARITY_DISABLE;
    settings.stop_bits = UART_STOP_BITS_1;
    settings.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    settings.source_clk = UART_SCLK_APB;
    if (uart_driver_install(port, 1024, 0, 0, nullptr, 0) != ESP_OK) return false;
    if (uart_param_config(port, &settings) == ESP_OK &&
        uart_set_pin(port, tx, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) == ESP_OK)
        return true;
    uart_driver_delete(port);
    return false;
}

} // namespace ControllerLink
