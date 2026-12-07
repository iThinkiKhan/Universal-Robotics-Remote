// Host checks for the WROOM-to-S3 frame protocol (firmware/include/ControllerLink.h).
#include "ControllerLink.h"
#include <stdio.h>

using namespace ControllerLink;

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); ++failures; } } while (0)

static const uint8_t stateExample[] = {0xa5,0x5a,0x01,0x01,0x2a,0x0d,0x01,0x01,0x00,0x00,0x00,0xe8,0x03,0x18,0xfc,0x00,0x00,0x00,0x00,0x21};
static const uint8_t requestExample[] = {0xa5,0x5a,0x01,0x02,0x30,0x01,0x01,0xbd};

static uint32_t clockMs = 0;

static bool feedAll(Receiver& r, const uint8_t* data, size_t n) {
    bool got = false;
    for (size_t i = 0; i < n; ++i) got |= r.feed(data[i], clockMs);
    return got;
}

static void encodesTheDocumentedExamples() {
    State s;
    s.fresh = true;
    s.buttons = 1;
    s.axes[0] = 1000;
    s.axes[1] = -1000;
    uint8_t frame[frameSize];
    encode(s, 0x2a, frame);
    CHECK(memcmp(frame, stateExample, sizeof(frame)) == 0);

    const uint8_t effect = hapticShort;
    uint8_t request[maxFrame];
    CHECK(encodeFrame(typeHapticRequest, 0x30, &effect, 1, request) == sizeof(requestExample));
    CHECK(memcmp(request, requestExample, sizeof(requestExample)) == 0);
}

static void receiverDecodesState() {
    Receiver r;
    CHECK(feedAll(r, stateExample, sizeof(stateExample)));
    const State s = r.state(clockMs);
    CHECK(s.fresh && s.buttons == 1 && s.axes[0] == 1000 && s.axes[1] == -1000 && s.axes[2] == 0);
    CHECK(r.received == 1 && r.rejected() == 0);
}

static void receiverRejectsBadCrcAndRecovers() {
    Receiver r;
    uint8_t bad[sizeof(stateExample)];
    memcpy(bad, stateExample, sizeof(bad));
    bad[19] ^= 0xff;
    CHECK(!feedAll(r, bad, sizeof(bad)));
    CHECK(r.rejected() >= 1 && r.received == 0);
    CHECK(feedAll(r, stateExample, sizeof(stateExample)));
}

static void receiverResyncsAfterDroppedByte() {
    Receiver r;
    uint8_t first[sizeof(stateExample)];
    memcpy(first, stateExample, sizeof(first));
    first[4] = 1;
    first[19] = crc8(first + 2, 17);
    feedAll(r, first, sizeof(first));
    // A frame with one byte lost, then a good frame: the good one must still arrive.
    CHECK(!feedAll(r, stateExample, 8));
    uint8_t second[sizeof(stateExample)];
    memcpy(second, stateExample, sizeof(second));
    second[4] = 3;
    second[19] = crc8(second + 2, 17);
    bool got = false;
    for (int i = 9; i < 20; ++i) got |= r.feed(stateExample[i], clockMs);
    got |= feedAll(r, second, sizeof(second));
    CHECK(got);
    CHECK(r.state(clockMs).fresh);
}

static void receiverDropsDuplicateAndOldSequence() {
    Receiver r;
    CHECK(feedAll(r, stateExample, sizeof(stateExample)));
    clockMs += 10;
    CHECK(!feedAll(r, stateExample, sizeof(stateExample)));
    CHECK(r.outOfOrder == 1 && r.received == 1);
    clockMs += 200; // Link went stale, so a repeated sequence is accepted again.
    CHECK(feedAll(r, stateExample, sizeof(stateExample)));
}

static void receiverGoesNeutralWhenStale() {
    Receiver r;
    CHECK(feedAll(r, stateExample, sizeof(stateExample)));
    CHECK(r.state(clockMs).buttons == 1);
    CHECK(r.state(clockMs + timeoutMs + 1).buttons == 0);
    CHECK(!r.online(clockMs + timeoutMs + 1));
}

static void freshnessClearZeroesTheState() {
    State s;
    s.fresh = false;
    s.buttons = 0x1ffff;
    s.axes[2] = 500;
    uint8_t frame[frameSize];
    encode(s, 1, frame);
    Receiver r;
    CHECK(feedAll(r, frame, sizeof(frame)));
    const State got = r.state(clockMs);
    CHECK(!got.fresh && got.buttons == 0 && got.axes[2] == 0);
}

static void receiverRejectsOutOfRangeAxisAndReservedButtons() {
    uint8_t frame[frameSize];
    memcpy(frame, stateExample, sizeof(frame));
    frame[11] = 0xe9; // LX = 1001
    frame[19] = crc8(frame + 2, 17);
    Receiver r;
    CHECK(!feedAll(r, frame, sizeof(frame)));
    CHECK(r.received == 0 && r.ignored == 1);
    memcpy(frame, stateExample, sizeof(frame));
    frame[10] = 0x02; // Button bit 25 is reserved
    frame[19] = crc8(frame + 2, 17);
    Receiver r2;
    CHECK(!feedAll(r2, frame, sizeof(frame)));
    CHECK(r2.received == 0);
}

static void receiverReadsHapticStatus() {
    const uint8_t payload[2] = {0x30, hapticAccepted};
    uint8_t frame[maxFrame];
    const size_t n = encodeFrame(typeHapticStatus, 7, payload, 2, frame);
    Receiver r;
    CHECK(n == 9);
    CHECK(!feedAll(r, frame, n)); // Status frames do not count as controller state.
    CHECK(r.haptic.valid && r.haptic.requestSequence == 0x30 && r.haptic.result == hapticAccepted && r.haptic.count == 1);
    const uint8_t bad[2] = {1, 9};
    const size_t m = encodeFrame(typeHapticStatus, 8, bad, 2, frame);
    feedAll(r, frame, m);
    CHECK(r.haptic.count == 1 && r.ignored == 1);
}

static void stateAndStatusInterleave() {
    Receiver r;
    uint8_t status[maxFrame], state[frameSize];
    const uint8_t payload[2] = {5, hapticUnavailable};
    State s;
    s.fresh = true;
    s.buttons = 4;
    for (uint8_t seq = 1; seq <= 6; ++seq) {
        if (seq % 2) {
            encode(s, seq, state);
            CHECK(feedAll(r, state, sizeof(state)));
        } else {
            const size_t n = encodeFrame(typeHapticStatus, seq, payload, 2, status);
            feedAll(r, status, n);
        }
        clockMs += 10;
    }
    CHECK(r.received == 3 && r.haptic.count == 3 && r.outOfOrder == 0);
}

static void requestReceiverDecodesAndDeduplicates() {
    RequestReceiver r;
    HapticRequest req;
    bool dup = false;
    bool got = false;
    for (size_t i = 0; i < sizeof(requestExample); ++i) got = r.feed(requestExample[i], req, dup);
    CHECK(got && !dup && req.sequence == 0x30 && req.effect == hapticShort);
    for (size_t i = 0; i < sizeof(requestExample); ++i) got = r.feed(requestExample[i], req, dup);
    CHECK(got && dup && r.duplicates == 1 && r.received == 1);
}

static void requestReceiverIgnoresOtherFramesAndNoise() {
    RequestReceiver r;
    HapticRequest req;
    bool dup;
    bool got = false;
    for (size_t i = 0; i < sizeof(stateExample); ++i) got |= r.feed(stateExample[i], req, dup);
    CHECK(!got && r.ignored == 1);
    const uint8_t noise[] = {0x00, 0xa5, 0xa5, 0x5a, 0x7f, 0xff};
    for (size_t i = 0; i < sizeof(noise); ++i) got |= r.feed(noise[i], req, dup);
    for (size_t i = 0; i < sizeof(requestExample); ++i) got = r.feed(requestExample[i], req, dup);
    CHECK(got && req.effect == hapticShort);
}

static void parserRejectsLongLengthAndBadVersion() {
    FrameParser p;
    Frame f;
    const uint8_t longFrame[] = {0xa5, 0x5a, 1, 1, 0, 200, 0, 0, 0, 0, 0, 0};
    bool got = false;
    for (size_t i = 0; i < sizeof(longFrame); ++i) got |= p.feed(longFrame[i], f);
    CHECK(!got && p.rejected >= 1);
    uint8_t v2[sizeof(requestExample)];
    memcpy(v2, requestExample, sizeof(v2));
    v2[2] = 2;
    v2[7 - 1] = crc8(v2 + 2, 5);
    for (size_t i = 0; i < sizeof(v2); ++i) got |= p.feed(v2[i], f);
    CHECK(!got);
    for (size_t i = 0; i < sizeof(requestExample); ++i) got = p.feed(requestExample[i], f);
    CHECK(got && f.type == typeHapticRequest);
}

int main() {
    encodesTheDocumentedExamples();
    receiverDecodesState();
    receiverRejectsBadCrcAndRecovers();
    receiverResyncsAfterDroppedByte();
    receiverDropsDuplicateAndOldSequence();
    receiverGoesNeutralWhenStale();
    freshnessClearZeroesTheState();
    receiverRejectsOutOfRangeAxisAndReservedButtons();
    receiverReadsHapticStatus();
    stateAndStatusInterleave();
    requestReceiverDecodesAndDeduplicates();
    requestReceiverIgnoresOtherFramesAndNoise();
    parserRejectsLongLengthAndBadVersion();
    if (failures) return 1;
    printf("controller link tests passed\n");
    return 0;
}
