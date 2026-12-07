#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Frame format shared by the WROOM and the S3. See docs/CONTROLLER_UART.md.
//   A5 5A | version | type | sequence | payload length | payload | CRC-8 (poly 0x07, over version..payload)
namespace ControllerLink {

constexpr int baud = 115200;
constexpr uint32_t intervalMs = 10;
constexpr uint32_t timeoutMs = 100;
constexpr uint8_t buttonCount = 17;
constexpr uint32_t buttonMask = (uint32_t{1} << buttonCount) - 1;
constexpr size_t frameSize = 20; // Controller state frame

constexpr uint8_t protocolVersion = 1;
constexpr uint8_t typeState = 1;
constexpr uint8_t typeHapticRequest = 2;
constexpr uint8_t typeHapticStatus = 3;
constexpr size_t frameOverhead = 7;
constexpr size_t maxPayload = 16;
constexpr size_t maxFrame = frameOverhead + maxPayload;

enum HapticEffect : uint8_t { hapticStop = 0, hapticShort = 1, hapticDouble = 2, hapticLong = 3, hapticEffectCount = 4 };
enum HapticResult : uint8_t { hapticAccepted = 0, hapticUnavailable = 1, hapticInvalid = 2 };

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

// Writes one frame and returns its length, or 0 if the payload is too long.
inline size_t encodeFrame(uint8_t type, uint8_t sequence, const uint8_t* payload, size_t length, uint8_t* out) {
    if (length > maxPayload) return 0;
    out[0] = 0xa5;
    out[1] = 0x5a;
    out[2] = protocolVersion;
    out[3] = type;
    out[4] = sequence;
    out[5] = static_cast<uint8_t>(length);
    if (length) memcpy(out + 6, payload, length);
    out[6 + length] = crc8(out + 2, 4 + length);
    return frameOverhead + length;
}

inline void encode(const State& state, uint8_t sequence, uint8_t (&frame)[frameSize]) {
    uint8_t payload[13];
    payload[0] = state.fresh ? 1 : 0;
    const uint32_t buttons = state.fresh ? state.buttons & buttonMask : 0;
    for (unsigned i = 0; i < 4; ++i) {
        payload[1 + i] = buttons >> (i * 8);
        const uint16_t axis = state.fresh ? static_cast<uint16_t>(state.axes[i]) : 0;
        payload[5 + i * 2] = axis;
        payload[6 + i * 2] = axis >> 8;
    }
    encodeFrame(typeState, sequence, payload, sizeof(payload), frame);
}

struct Frame {
    uint8_t type = 0;
    uint8_t sequence = 0;
    uint8_t length = 0;
    uint8_t payload[maxPayload] = {};
};

// Byte-at-a-time frame finder. Rejects bad versions, impossible lengths and bad CRCs, and
// resynchronises on the next sync marker (an embedded marker costs at most one frame).
class FrameParser {
public:
    uint32_t rejected = 0;

    bool feed(uint8_t byte, Frame& out) {
        if (used == sizeof(buffer)) dropFirst(); // Cannot happen; keeps the buffer bounded.
        buffer[used++] = byte;
        for (;;) {
            while (used >= 2 && (buffer[0] != 0xa5 || buffer[1] != 0x5a))
                dropFirst();
            if (used < 6) return false;
            const size_t length = buffer[5];
            if (buffer[2] != protocolVersion || length > maxPayload) {
                ++rejected;
                dropFirst();
                continue;
            }
            const size_t total = frameOverhead + length;
            if (used < total) return false;
            if (crc8(buffer + 2, 4 + length) != buffer[total - 1]) {
                ++rejected;
                dropFirst();
                continue;
            }
            out.type = buffer[3];
            out.sequence = buffer[4];
            out.length = static_cast<uint8_t>(length);
            memcpy(out.payload, buffer + 6, length);
            used -= total;
            if (used) memmove(buffer, buffer + total, used);
            return true;
        }
    }

private:
    uint8_t buffer[maxFrame] = {};
    size_t used = 0;

    void dropFirst() {
        if (used) memmove(buffer, buffer + 1, --used);
    }
};

// Tracks the order of frames in one direction. Returns false for a duplicate or older frame
// while the link is live.
class Sequence {
public:
    bool accept(uint8_t sequence, bool live) {
        const uint8_t delta = sequence - last;
        const bool ok = !live || !(delta == 0 || delta > 127);
        if (ok) last = sequence;
        return ok;
    }

private:
    uint8_t last = 0;
};

struct HapticStatus {
    bool valid = false;
    uint8_t requestSequence = 0;
    uint8_t result = 0;
    uint32_t count = 0;
    uint32_t at = 0;
};

// S3 side: controller state and haptic status frames from the WROOM.
class Receiver {
public:
    uint32_t received = 0;
    uint32_t outOfOrder = 0;
    uint32_t ignored = 0;
    HapticStatus haptic;

    uint32_t rejected() const { return parser.rejected; }
    bool online(uint32_t now) const { return haveFrame && now - lastAt <= timeoutMs; }
    uint32_t age(uint32_t now) const { return haveFrame ? now - lastAt : 0; }
    State state(uint32_t now) const { return online(now) && latest.fresh ? latest : State{}; }

    // Returns true when a controller state frame was accepted.
    bool feed(uint8_t byte, uint32_t now) {
        Frame frame;
        if (!parser.feed(byte, frame)) return false;
        if (!order.accept(frame.sequence, online(now))) {
            ++outOfOrder;
            return false;
        }
        if (frame.type == typeState) {
            State candidate;
            if (!decodeState(frame, candidate)) {
                ++ignored;
                return false;
            }
            ++received;
            haveFrame = true;
            lastAt = now;
            latest = candidate;
            return true;
        }
        if (frame.type == typeHapticStatus && frame.length == 2 && frame.payload[1] <= hapticInvalid) {
            haptic.valid = true;
            haptic.requestSequence = frame.payload[0];
            haptic.result = frame.payload[1];
            haptic.at = now;
            ++haptic.count;
            return false;
        }
        ++ignored;
        return false;
    }

private:
    FrameParser parser;
    Sequence order;
    bool haveFrame = false;
    uint32_t lastAt = 0;
    State latest;

    static bool decodeState(const Frame& frame, State& state) {
        if (frame.length != 13 || frame.payload[0] > 1) return false;
        state.fresh = frame.payload[0] == 1;
        for (unsigned i = 0; i < 4; ++i) {
            state.buttons |= uint32_t{frame.payload[1 + i]} << (i * 8);
            const int32_t raw = frame.payload[5 + i * 2] | (int32_t{frame.payload[6 + i * 2]} << 8);
            const int32_t axis = raw < 32768 ? raw : raw - 65536;
            if (axis < -1000 || axis > 1000) return false;
            state.axes[i] = axis;
        }
        return (state.buttons & ~buttonMask) == 0;
    }
};

struct HapticRequest {
    uint8_t sequence = 0;
    uint8_t effect = 0;
};

// WROOM side: haptic request frames from the S3. A repeated sequence number is flagged as a
// duplicate so the effect is not replayed.
class RequestReceiver {
public:
    uint32_t received = 0;
    uint32_t duplicates = 0;
    uint32_t ignored = 0;

    uint32_t rejected() const { return parser.rejected; }

    // Returns true when a new request is ready in `request`; `duplicate` is set when the same
    // request sequence is received again (the status should be repeated, the effect not).
    bool feed(uint8_t byte, HapticRequest& request, bool& duplicate) {
        Frame frame;
        duplicate = false;
        if (!parser.feed(byte, frame)) return false;
        if (frame.type != typeHapticRequest || frame.length != 1) {
            ++ignored;
            return false;
        }
        request.sequence = frame.sequence;
        request.effect = frame.payload[0];
        if (haveLast && frame.sequence == lastSequence) {
            ++duplicates;
            duplicate = true;
            return true;
        }
        haveLast = true;
        lastSequence = frame.sequence;
        ++received;
        return true;
    }

private:
    FrameParser parser;
    bool haveLast = false;
    uint8_t lastSequence = 0;
};

} // namespace ControllerLink
