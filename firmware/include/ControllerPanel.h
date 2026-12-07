#pragma once

#include "ControllerUart.h"
#include "Console.h"
#include "StripeCanvas.h"

class ControllerPanel {
public:
    void begin(int rx) {
        ready = ControllerLink::beginUart(port, UART_PIN_NO_CHANGE, rx);
    }

    bool poll(uint32_t now) {
        if (!ready) return false;
        uint8_t data[128];
        const int bytes = uart_read_bytes(port, data, sizeof(data), 0);
        const uint32_t previouslySeen = seen;
        for (int i = 0; i < bytes; ++i)
            if (receiver.feed(data[i], now)) seen |= receiver.state(now).buttons;
        const auto next = receiver.state(now);
        const bool online = receiver.online(now);
        bool changed = online != uartLive || next.fresh != state.fresh || next.buttons != state.buttons ||
                       seen != previouslySeen;
        for (unsigned i = 0; i < 4; ++i)
            changed |= abs(int(next.axes[i]) - int(state.axes[i])) >= 8 ||
                       (next.axes[i] == 0 && state.axes[i] != 0);
        state = next;
        uartLive = online;
        return changed;
    }

    void clearSeen() { seen = 0; }

    void report(uint32_t now) const {
        Console.printf("CONTROLLER ready=%d uart=%d fresh=%d rx=%lu rejected=%lu order=%lu age_ms=%lu buttons=%05lx seen=%05lx lx=%d ly=%d rx_axis=%d ry=%d\n",
            ready, receiver.online(now), state.fresh, static_cast<unsigned long>(receiver.received),
            static_cast<unsigned long>(receiver.rejected), static_cast<unsigned long>(receiver.outOfOrder),
            static_cast<unsigned long>(receiver.age(now)), static_cast<unsigned long>(state.buttons),
            static_cast<unsigned long>(seen), state.axes[0], state.axes[1], state.axes[2], state.axes[3]);
    }

    void draw(StripeCanvas& canvas) const {
        constexpr uint16_t white = 0xffff, bg = 0x0862, muted = 0x94b3, accent = 0xffe6;
        constexpr uint16_t active = 0x65ec, panel = 0x1145, border = 0x3289;
        canvas.setTextSize(1);
        canvas.setCursor(14, 59);
        canvas.setTextColor(state.fresh ? active : accent);
        canvas.print(!ready ? "UART ERROR" : !uartLive ? "WAITING FOR UART" :
                     state.fresh ? "CONTROLLER LIVE" : "UART LIVE / WAITING FOR BLUETOOTH");

        static const char* axisNames[] = {"LX", "LY", "RX", "RY"};
        for (unsigned i = 0; i < 4; ++i) {
            const int x = i < 2 ? 14 : 164;
            const int y = 75 + (i % 2) * 22;
            char label[15];
            snprintf(label, sizeof(label), "%s %+5d", axisNames[i], state.axes[i]);
            canvas.setCursor(x, y);
            canvas.setTextColor(white);
            canvas.print(label);
            canvas.drawRect(x, y + 10, 141, 5, border);
            canvas.drawFastVLine(x + 70, y + 10, 5, muted);
            const int extent = state.axes[i] * 68 / 1000;
            if (extent)
                canvas.fillRect(x + 70 + min(extent, 0), y + 11, abs(extent), 3, active);
        }

        static const char* labels[] = {
            "A","B","X","Y","UP","RT","DN","LT","L",
            "ZL","R","ZR","L3","R3","-","HOME","+"
        };
        static_assert(sizeof(labels) / sizeof(labels[0]) == ControllerLink::buttonCount, "Button labels");
        for (unsigned i = 0; i < ControllerLink::buttonCount; ++i) {
            const int x = 14 + (i % 9) * 33;
            const int y = 121 + (i / 9) * 24;
            const uint32_t bit = uint32_t{1} << i;
            const bool down = (state.buttons & bit) != 0;
            canvas.fillRoundRect(x, y, 30, 20, 3, down ? active : panel);
            canvas.drawRoundRect(x, y, 30, 20, 3, seen & bit ? active : border);
            canvas.setCursor(x + (30 - 6 * int(strlen(labels[i]))) / 2, y + 6);
            canvas.setTextColor(down ? bg : white);
            canvas.print(labels[i]);
        }

        char summary[33];
        snprintf(summary, sizeof(summary), "SEEN %d/17  FRAME ERRORS %lu",
                 __builtin_popcount(seen), static_cast<unsigned long>(receiver.rejected));
        canvas.setCursor(14, 167);
        canvas.setTextColor(muted);
        canvas.print(summary);

        // Names of every button currently held, large, for as long as it is held.
        char held[25] = "";
        size_t used = 0;
        for (unsigned i = 0; i < ControllerLink::buttonCount; ++i) {
            if (!(state.buttons & (uint32_t{1} << i))) continue;
            const size_t need = strlen(labels[i]) + (used ? 1 : 0);
            if (used + need >= sizeof(held)) break;
            if (used) held[used++] = ' ';
            strcpy(held + used, labels[i]);
            used += strlen(labels[i]);
        }
        canvas.setTextSize(2);
        canvas.setCursor(14, 179);
        canvas.setTextColor(active);
        canvas.print(held);
        canvas.setTextSize(1);
    }

private:
    static constexpr uart_port_t port = UART_NUM_1;
    ControllerLink::Receiver receiver;
    ControllerLink::State state;
    uint32_t seen = 0;
    bool ready = false;
    bool uartLive = false;
};
