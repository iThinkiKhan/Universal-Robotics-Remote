#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace ControllerLink {

constexpr int baud = 115200;
constexpr uint32_t intervalMs = 10;
constexpr uint32_t timeoutMs = 100;
constexpr uint8_t buttonCount = 17;
constexpr uint32_t buttonMask = (uint32_t{1} << buttonCount) - 1;
constexpr size_t frameSize = 20;

struct State {
    bool fresh = false;
    uint32_t buttons = 0;
    int16_t axes[4] = {};
};

inline uint8_t crc8(const uint8_t* data, size_t length) {
    uint8_t crc = 0;
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc & 0x80) ? 0x07 : 0);
    }
    return crc;
}

inline void encode(const State& state, uint8_t sequence, uint8_t (&frame)[frameSize]) {
    frame[0] = 0xa5;
    frame[1] = 0x5a;
    frame[2] = 1;  // Version
    frame[3] = 1;  // Controller state
    frame[4] = sequence;
    frame[5] = 13; // Payload length
    frame[6] = state.fresh ? 1 : 0;
    const uint32_t buttons = state.fresh ? state.buttons & buttonMask : 0;
    for (unsigned i = 0; i < 4; ++i) {
        frame[7 + i] = buttons >> (i * 8);
        const uint16_t axis = state.fresh ? static_cast<uint16_t>(state.axes[i]) : 0;
        frame[11 + i * 2] = axis;
        frame[12 + i * 2] = axis >> 8;
    }
    frame[19] = crc8(frame + 2, 17);
}

class Receiver {
public:
    uint32_t received = 0;
    uint32_t rejected = 0;
    uint32_t outOfOrder = 0;

    bool online(uint32_t now) const { return haveFrame && now - lastAt <= timeoutMs; }
    uint32_t age(uint32_t now) const { return haveFrame ? now - lastAt : 0; }
    State state(uint32_t now) const { return online(now) && latest.fresh ? latest : State{}; }

    bool feed(uint8_t byte, uint32_t now) {
        frame[used++] = byte;
        while (used >= 2 && (frame[0] != 0xa5 || frame[1] != 0x5a))
            dropFirst();
        if (used != frameSize) return false;

        State candidate;
        if (!decode(candidate)) {
            ++rejected;
            // Keep an embedded sync marker so a dropped byte costs at most one frame.
            dropFirst();
            while (used >= 2 && (frame[0] != 0xa5 || frame[1] != 0x5a))
                dropFirst();
            return false;
        }

        used = 0;
        const uint8_t delta = frame[4] - lastSeq;
        if (online(now) && (delta == 0 || delta > 127)) {
            ++outOfOrder;
            return false;
        }
        ++received;
        haveFrame = true;
        lastAt = now;
        lastSeq = frame[4];
        latest = candidate;
        return true;
    }

private:
    uint8_t frame[frameSize] = {};
    size_t used = 0;
    bool haveFrame = false;
    uint8_t lastSeq = 0;
    uint32_t lastAt = 0;
    State latest;

    void dropFirst() { memmove(frame, frame + 1, --used); }

    bool decode(State& state) const {
        if (frame[2] != 1 || frame[3] != 1 || frame[5] != 13 ||
            frame[6] > 1 || crc8(frame + 2, 17) != frame[19])
            return false;
        state.fresh = frame[6] == 1;
        for (unsigned i = 0; i < 4; ++i) {
            state.buttons |= uint32_t{frame[7 + i]} << (i * 8);
            const int32_t raw = frame[11 + i * 2] | (int32_t{frame[12 + i * 2]} << 8);
            const int32_t axis = raw < 32768 ? raw : raw - 65536;
            if (axis < -1000 || axis > 1000) return false;
            state.axes[i] = axis;
        }
        return (state.buttons & ~buttonMask) == 0;
    }
};

} // namespace ControllerLink
