#include <Arduino.h>
#include "../../include/ControllerUart.h"
#include <Bluepad32.h>
#include <Preferences.h>
#include <atomic>
#include <bt/uni_bt.h>
#include <bt/uni_bt_allowlist.h>
#include <bt/uni_bt_bredr.h>
extern "C" {
#include <parser/uni_hid_parser_wii.h>
}
#include <uni_hid_device.h>

// Standalone Bluetooth input test for the GH-Wii U002 clone. Input logging only: no GPIO taps,
// Wi-Fi or actuator path. The secondary UART sends decoded controller state.
//
// What this clone needs (observed on one unit, 2026-11-13; see README):
//   * limited inquiry (LIAC) while the gamepad is in SYNC mode;
//   * the library's name and SDP queries skipped (they time out), so the Wii decoder is chosen
//     by an address-scoped profile;
//   * its trimmed 12-byte memory-read reply is not usable by the library, so the setup that
//     the library would do is done here: player-1 LED, then data reporting mode 0x3d.
//   Any other data reporting mode made this unit stop responding after one acknowledgment.
static const char* VERSION = "0.1.20-haptic";

static btstack_packet_callback_registration_t discoveryHandler = {};
static btstack_context_callback_registration_t diagnosticRequest = {};
static bool discoveryRegistered = false;
static uint32_t classicDiscoveries = 0;
static std::atomic<bool> diagnosticQueued{false};
static btstack_context_callback_registration_t inquiryModeRequest = {};
static btstack_timer_source_t inquiryModeTimer = {};
static std::atomic<bool> inquiryModeQueued{false};
static uint32_t currentInquiryLap = GAP_IAC_GENERAL_INQUIRY;

static std::atomic<bool> cloneProfileEnabled{false};
static std::atomic<bool> cloneProfileQueued{false};
static bd_addr_t cloneTarget = {};
static bd_addr_t pendingCloneTarget = {};
static btstack_context_callback_registration_t cloneProfileRequest = {};
static uni_error_t (*previousDiscovery)(bd_addr_t, const char*, uint16_t, uint8_t) = nullptr;
static void (*previousDeviceConnected)(uni_hid_device_t*) = nullptr;
static void (*previousDeviceDisconnected)(uni_hid_device_t*) = nullptr;
static const char* PROFILE_NAMESPACE = "urr-wroom";
static const char* PROFILE_KEY = "peer";

static bool collectingTarget = false;
static char targetText[18] = {};
static unsigned targetLength = 0;
static bool targetOverflow = false;

// Setup sequence sent after the clone's memory-read reply: step 0 LED, step 1 report mode.
static btstack_context_callback_registration_t setupRequest = {};
static std::atomic<uint32_t> setupStartMs{0};
static std::atomic<unsigned> setupStep{0};
static std::atomic<bool> setupQueued{false};
static const uint32_t SETUP_DELAY_MS[] = {500, 2500, 3500};
static const unsigned SETUP_STEPS = sizeof(SETUP_DELAY_MS) / sizeof(SETUP_DELAY_MS[0]);

// Decoded input state (Wii U Pro extension data inside report 0x3d). Layout assumed from the
// public Wii U Pro format; axis values are raw 12-bit counts, uncalibrated.
static uint32_t inputReports = 0;
static uint32_t lastReportMs = 0;
static uint32_t lastPrintMs = 0;
static bool streamStaleReported = false;
static uint16_t lastAxis[4] = {};
static uint8_t lastButtons[3] = {};
static uint32_t lastHeartbeat = 0;

constexpr uart_port_t controllerPort = UART_NUM_2;
constexpr int controllerTx = 17; // WROOM UART TX from hardware/signals.json
constexpr int controllerRx = 16; // Haptic return leg from the S3 (button_link_tx)
static bool controllerUartReady = false;
static portMUX_TYPE controllerInputLock = portMUX_INITIALIZER_UNLOCKED;
static ControllerLink::State controllerInput;
static uint32_t controllerInputAt = 0;

static int16_t normalizeAxis(uint16_t raw) {
    const int delta = int(raw) - 2047;
    return constrain((delta * 1000) / (delta < 0 ? 895 : 897), -1000, 1000);
}

static void publishControllerInput(const uint16_t (&axes)[4], const uint8_t (&buttons)[3], uint32_t now) {
    // Extension report bits are active low. The order is the ControllerLink mask order.
    // This GH-Wii U002 clone reports its front bumpers (L, R) in the bits the standard Wii U Pro
    // format calls ZL and ZR and the reverse, so those two pairs are swapped here (owner report, 2026-12-06).
    constexpr uint8_t byte[] = {1,1,1,1,1,0,0,1,1,0,1,0,2,2,0,0,0};
    constexpr uint8_t mask[] = {0x10,0x40,0x08,0x20,1,0x80,0x40,2,0x80,0x20,4,2,2,1,0x10,8,4};
    static_assert(sizeof(byte) == ControllerLink::buttonCount, "Controller button count");
    static_assert(sizeof(byte) == sizeof(mask), "Controller mask count");
    ControllerLink::State next;
    next.fresh = true;
    for (unsigned i = 0; i < ControllerLink::buttonCount; ++i)
        if (!(buttons[byte[i]] & mask[i])) next.buttons |= uint32_t{1} << i;
    next.axes[0] = normalizeAxis(axes[0]);
    next.axes[1] = normalizeAxis(axes[2]);  // up positive (owner check 2026-12-06)
    next.axes[2] = normalizeAxis(axes[1]);
    next.axes[3] = normalizeAxis(axes[3]);
    portENTER_CRITICAL(&controllerInputLock);
    controllerInput = next;
    controllerInputAt = now;
    portEXIT_CRITICAL(&controllerInputLock);
}

static void invalidateControllerInput() {
    portENTER_CRITICAL(&controllerInputLock);
    controllerInput.fresh = false;
    portEXIT_CRITICAL(&controllerInputLock);
}

static uint8_t controllerTxSequence = 0; // One counter for every frame the WROOM sends.

static bool controllerFresh(uint32_t now) {
    portENTER_CRITICAL(&controllerInputLock);
    const bool fresh = controllerInput.fresh && now - controllerInputAt <= ControllerLink::timeoutMs;
    portEXIT_CRITICAL(&controllerInputLock);
    return fresh;
}

static void sendControllerFrame(uint32_t now) {
    static uint32_t lastSent = 0;
    if (!controllerUartReady || now - lastSent < ControllerLink::intervalMs) return;
    lastSent = now;

    ControllerLink::State state;
    uint32_t capturedAt;
    portENTER_CRITICAL(&controllerInputLock);
    state = controllerInput;
    capturedAt = controllerInputAt;
    portEXIT_CRITICAL(&controllerInputLock);
    state.fresh = state.fresh && millis() - capturedAt <= ControllerLink::timeoutMs;

    uint8_t frame[ControllerLink::frameSize];
    ControllerLink::encode(state, controllerTxSequence++, frame);
    // A frame takes under 2 ms. The FIFO drains before the next 10 ms tick.
    uart_tx_chars(controllerPort, reinterpret_cast<const char*>(frame), sizeof(frame));
}

// ---- Haptics -------------------------------------------------------------------------------
// The GH-Wii U002 has one on/off motor, driven by bit 0 of any Wii output report. Effects are
// timed here (never by the S3), bounded (none longer than 600 ms), and cancelled when the Bluetooth input goes stale.
// There is no strength control, so effect strength comes from duration: a pulse under about 150 ms is weak (owner, 2026-12-06).
struct HapticSegment { bool on; uint16_t ms; };
static const HapticSegment HAPTIC_SHORT[] = {{true, 200}};
static const HapticSegment HAPTIC_DOUBLE[] = {{true, 200}, {false, 120}, {true, 200}};
static const HapticSegment HAPTIC_LONG[] = {{true, 600}};
struct HapticPattern { const HapticSegment* segments; unsigned count; };
static const HapticPattern HAPTIC_PATTERNS[] = {
    {nullptr, 0}, {HAPTIC_SHORT, 1}, {HAPTIC_DOUBLE, 3}, {HAPTIC_LONG, 1}};
static_assert(sizeof(HAPTIC_PATTERNS) / sizeof(HAPTIC_PATTERNS[0]) == ControllerLink::hapticEffectCount, "Haptic patterns");

static ControllerLink::RequestReceiver hapticRequests;
static btstack_context_callback_registration_t rumbleRequest = {};
static std::atomic<bool> rumbleWanted{false};
static std::atomic<bool> rumbleQueued{false};
static uint8_t activeEffect = 0;
static uint32_t effectStartMs = 0;
static bool motorCommanded = false;
static uint8_t lastRequestSequence = 0;
static uint8_t lastRequestResult = 0;
static uint32_t hapticAcceptedCount = 0, hapticRefusedCount = 0;

// Runs on the Bluetooth thread: output report 0x10 carries only the rumble bit.
static void sendRumble(void*) {
    rumbleQueued.store(false);
    auto* device = uni_hid_device_get_instance_for_address(cloneTarget);
    if (!device) return;
    const uint8_t report[] = {0xa2, 0x10, static_cast<uint8_t>(rumbleWanted.load() ? 1 : 0)};
    uni_hid_device_send_intr_report(device, report, sizeof(report));
}

static void setMotor(bool on) {
    if (on == motorCommanded) return;
    motorCommanded = on;
    rumbleWanted.store(on);
    if (!rumbleQueued.exchange(true)) btstack_run_loop_execute_on_main_thread(&rumbleRequest);
}

static void sendHapticStatus(uint8_t requestSequence, uint8_t result) {
    if (!controllerUartReady) return;
    const uint8_t payload[2] = {requestSequence, result};
    uint8_t frame[ControllerLink::maxFrame];
    const size_t length = ControllerLink::encodeFrame(ControllerLink::typeHapticStatus, controllerTxSequence++, payload, sizeof(payload), frame);
    uart_tx_chars(controllerPort, reinterpret_cast<const char*>(frame), length);
}

static uint8_t startHaptic(uint8_t effect, uint32_t now) {
    if (effect >= ControllerLink::hapticEffectCount) return ControllerLink::hapticInvalid;
    if (effect == ControllerLink::hapticStop) {
        activeEffect = 0;
        setMotor(false);
        return ControllerLink::hapticAccepted;
    }
    if (!controllerFresh(now)) return ControllerLink::hapticUnavailable;
    activeEffect = effect; // A new request replaces a running effect.
    effectStartMs = now;
    return ControllerLink::hapticAccepted;
}

static void pollHaptics(uint32_t now) {
    if (!controllerUartReady) return;
    uint8_t data[64];
    const int bytes = uart_read_bytes(controllerPort, data, sizeof(data), 0);
    for (int i = 0; i < bytes; ++i) {
        ControllerLink::HapticRequest request;
        bool duplicate = false;
        if (!hapticRequests.feed(data[i], request, duplicate)) continue;
        if (!duplicate) {
            lastRequestSequence = request.sequence;
            lastRequestResult = startHaptic(request.effect, now);
            if (lastRequestResult == ControllerLink::hapticAccepted) ++hapticAcceptedCount; else ++hapticRefusedCount;
            Serial.printf("HAPTIC request seq=%u effect=%u result=%u\n", request.sequence, request.effect, lastRequestResult);
        }
        sendHapticStatus(request.sequence, request.sequence == lastRequestSequence ? lastRequestResult : ControllerLink::hapticInvalid);
    }

    if (activeEffect && !controllerFresh(now)) {
        activeEffect = 0; // Link loss cancels the effect.
        Serial.println("HAPTIC cancelled input_stale=1");
    }
    bool on = false;
    if (activeEffect) {
        const HapticPattern& pattern = HAPTIC_PATTERNS[activeEffect];
        const uint32_t elapsed = now - effectStartMs;
        uint32_t end = 0;
        bool finished = true;
        for (unsigned i = 0; i < pattern.count; ++i) {
            const uint32_t start = end;
            end += pattern.segments[i].ms;
            if (elapsed >= start && elapsed < end) {
                on = pattern.segments[i].on;
                finished = false;
            }
        }
        if (finished) activeEffect = 0;
    }
    setMotor(on);
}

static void sendSetupStep(void*) {
    auto* device = uni_hid_device_get_instance_for_address(cloneTarget);
    const unsigned step = setupStep.load();
    if (device) {
        if (step == 0) {
            // Player-1 LED exactly as Bluepad32 sends it (seat 1 << 4, no rumble).
            const uint8_t led[] = {0xa2, 0x11, 0x10};
            uni_hid_device_send_intr_report(device, led, sizeof(led));
            Serial.println("SETUP player_led=1");
        } else if (step == 1) {
            // Data reporting mode 0x3d, continuous: 21 extension bytes per report.
            const uint8_t mode[] = {0xa2, 0x12, 0x04, 0x3d};
            uni_hid_device_send_intr_report(device, mode, sizeof(mode));
            Serial.println("SETUP report_mode=3d continuous=1");
        } else if (step == 2) {
            // The library deletes a device that has not reached "ready" when its one-shot
            // connection timer fires (about 13-17 s). Our setup replaces the library's, so
            // declare the device ready ourselves; this also removes that timer.
            Serial.printf("SETUP mark_ready=%d\n", uni_hid_device_set_ready_complete(device));
        }
    }
    setupStep.store(step + 1);
    setupQueued.store(false);
}

static uint16_t axis12(const uint8_t* ext, unsigned index) {
    return static_cast<uint16_t>(ext[index] | ((ext[index + 1] & 0x0f) << 8));
}

static void handleInputReport(const uint8_t* report) {
    const uint8_t* ext = report + 1;
    const uint32_t now = millis();
    ++inputReports;
    lastReportMs = now;
    streamStaleReported = false;
    uint16_t axes[4] = {axis12(ext, 0), axis12(ext, 2), axis12(ext, 4), axis12(ext, 6)};  // LX RX LY RY
    const uint8_t buttons[3] = {ext[8], ext[9], ext[10]};
    publishControllerInput(axes, buttons, now);
    const bool buttonsChanged = memcmp(buttons, lastButtons, sizeof(buttons)) != 0;
    bool axesMoved = false;
    for (unsigned i = 0; i < 4; ++i)
        if (abs(static_cast<int>(axes[i]) - static_cast<int>(lastAxis[i])) > 2) axesMoved = true;
    if (inputReports > 1 && !buttonsChanged && !(axesMoved && now - lastPrintMs >= 50)) return;
    lastPrintMs = now;
    memcpy(lastAxis, axes, sizeof(axes));
    memcpy(lastButtons, buttons, sizeof(buttons));
    Serial.printf("INPUT n=%lu ms=%lu lx=%u ly=%u rx=%u ry=%u b=%02x,%02x,%02x\n",
                  static_cast<unsigned long>(inputReports), static_cast<unsigned long>(now),
                  axes[0], axes[2], axes[1], axes[3], buttons[0], buttons[1], buttons[2]);
}

// Report parser installed for the profiled clone only. Runs on the Bluetooth thread.
static void cloneReport(uni_hid_device_t* device, const uint8_t* report, uint16_t length) {
    if (length < 1) return;
    switch (report[0]) {
        case 0x3d:
            if (length >= 12) handleInputReport(report);
            break;
        case 0x21:
            // The clone's read reply is trimmed to its real size (12 bytes), which the library
            // rejects, so the library's own setup never runs. Start ours instead.
            Serial.printf("SETUP read_reply len=%u\n", length);
            setupStep.store(0);
            setupStartMs.store(millis());
            break;
        case 0x20:
        case 0x22:
            // Status and acknowledgment reports drive the library's own extension init and
            // identity read, so they must still reach its parser. Not logged.
            uni_hid_parser_wii_parse_input_report(device, report, length);
            break;
        default:
            Serial.printf("UNEXPECTED_REPORT id=%02x len=%u\n", report[0], length);
            break;
    }
}

static bool isCloneTarget(const uint8_t* address) {
    return cloneProfileEnabled.load() && bd_addr_cmp(address, cloneTarget) == 0;
}

static void applyCloneProfile(uni_hid_device_t* device, const char* source) {
    uni_hid_device_set_name(device, "GH-Wii U002 compatibility test");
    // These select the decoder path; they are not identity values returned by the clone.
    uni_hid_device_set_vendor_id(device, 0x057e);
    uni_hid_device_set_product_id(device, 0x0330);
    uni_hid_device_guess_controller_type_from_pid_vid(device);
    device->report_parser.parse_input_report = &cloneReport;
    device->sdp_query_type = SDP_QUERY_NOT_NEEDED;
    // For incoming connections, on_device_connected runs after the HID interrupt
    // channel opens, immediately before the Bluepad32 FSM would query the name.
    uni_bt_conn_set_state(&device->conn, UNI_BT_CONN_STATE_REMOTE_NAME_FETCHED);
    setupStartMs.store(0);
    setupStep.store(0);
    inputReports = 0;
    invalidateControllerInput();
    Serial.printf("WII_PROFILE_APPLIED assumed_vid=057e assumed_pid=0330 name_query=skip sdp=skip source=%s\n", source);
}

static uni_error_t cloneDiscovery(bd_addr_t address, const char* name, uint16_t cod, uint8_t rssi) {
    if (previousDiscovery) {
        const auto result = previousDiscovery(address, name, cod, rssi);
        if (result != UNI_ERROR_SUCCESS) return result;
    }
    if (!isCloneTarget(address) || uni_hid_device_get_instance_for_address(address))
        return UNI_ERROR_SUCCESS;
    auto* device = uni_hid_device_create(address);
    if (!device) return UNI_ERROR_NO_SLOTS;
    uni_hid_device_set_cod(device, cod);
    applyCloneProfile(device, "discovery");
    return UNI_ERROR_SUCCESS;
}

static void cloneConnected(uni_hid_device_t* device) {
    if (uni_hid_device_is_incoming(device) && isCloneTarget(device->conn.btaddr))
        applyCloneProfile(device, "incoming");
    if (previousDeviceConnected) previousDeviceConnected(device);
}

static void cloneDisconnected(uni_hid_device_t* device) {
    if (isCloneTarget(device->conn.btaddr)) invalidateControllerInput();
    if (previousDeviceDisconnected) previousDeviceDisconnected(device);
}

static bool loadCloneProfile() {
    Preferences preferences;
    return preferences.begin(PROFILE_NAMESPACE, false) &&
           preferences.getBytesLength(PROFILE_KEY) == sizeof(cloneTarget) &&
           preferences.getBytes(PROFILE_KEY, cloneTarget, sizeof(cloneTarget)) == sizeof(cloneTarget);
}

static bool saveCloneProfile() {
    Preferences preferences;
    return preferences.begin(PROFILE_NAMESPACE, false) &&
           preferences.putBytes(PROFILE_KEY, pendingCloneTarget, sizeof(pendingCloneTarget)) == sizeof(pendingCloneTarget);
}

static void forgetSavedCloneProfile() {
    Preferences preferences;
    if (!preferences.begin(PROFILE_NAMESPACE, false) ||
        (preferences.isKey(PROFILE_KEY) && !preferences.remove(PROFILE_KEY))) {
        Serial.println("WII_PROFILE_STORAGE_ERROR");
        return;
    }
    Serial.println("WII_PROFILE_SAVED_TARGET_CLEARED restart_to_disarm");
}

static void enableCloneProfile(void*) {
    bd_addr_copy(cloneTarget, pendingCloneTarget);
    cloneProfileEnabled.store(true);
    cloneProfileQueued.store(false);
    Serial.println("WII_PROFILE_ARMED target_scoped=1 metadata_is_assumed=1");
}

static void finishTargetCommand() {
    collectingTarget = false;
    targetText[targetLength] = '\0';
    unsigned bytes[6] = {};
    if (targetOverflow || targetLength != 17 ||
        sscanf(targetText, "%2x:%2x:%2x:%2x:%2x:%2x", &bytes[0], &bytes[1], &bytes[2],
               &bytes[3], &bytes[4], &bytes[5]) != 6) {
        Serial.println("WII_PROFILE_INVALID_ADDRESS");
        return;
    }
    if (cloneProfileEnabled.load() || cloneProfileQueued.exchange(true)) {
        Serial.println("WII_PROFILE_ALREADY_ARMED_OR_PENDING reset_to_change_target");
        return;
    }
    for (unsigned i = 0; i < 6; ++i) pendingCloneTarget[i] = static_cast<uint8_t>(bytes[i]);
    if (!saveCloneProfile()) Serial.println("WII_PROFILE_STORAGE_ERROR session_only=1");
    btstack_run_loop_execute_on_main_thread(&cloneProfileRequest);
}

static void discoveryEvent(uint8_t type, uint16_t, uint8_t* packet, uint16_t) {
    if (type != HCI_EVENT_PACKET) return;
    switch (hci_event_packet_get_type(packet)) {
        case GAP_EVENT_INQUIRY_RESULT:
            ++classicDiscoveries;
            Serial.printf("DISCOVERED cod=%06lx rssi=%d name=%.*s\n",
                          static_cast<unsigned long>(gap_event_inquiry_result_get_class_of_device(packet)),
                          static_cast<int8_t>(gap_event_inquiry_result_get_rssi(packet)),
                          gap_event_inquiry_result_get_name_len(packet),
                          reinterpret_cast<const char*>(gap_event_inquiry_result_get_name(packet)));
            break;
        case HCI_EVENT_CONNECTION_REQUEST: {
            bd_addr_t address;
            hci_event_connection_request_get_bd_addr(packet, address);
            if (isCloneTarget(address)) Serial.println("WII_WAKE_CONNECTION_REQUEST");
            break;
        }
        case HCI_EVENT_CONNECTION_COMPLETE:
            Serial.printf("HCI_CONNECTION status=%u\n", hci_event_connection_complete_get_status(packet));
            break;
        case HCI_EVENT_AUTHENTICATION_COMPLETE:
            Serial.printf("HCI_AUTH status=%u\n", hci_event_authentication_complete_get_status(packet));
            break;
        case HCI_EVENT_DISCONNECTION_COMPLETE:
            Serial.printf("HCI_DISCONNECT reason=%u reports=%lu\n",
                          hci_event_disconnection_complete_get_reason(packet),
                          static_cast<unsigned long>(inputReports));
            setupStartMs.store(0);
            setupStep.store(0);
            break;
    }
}

// Register and inspect the stack from its own thread.
static void bluetoothDiagnostics(void*) {
    if (!discoveryRegistered) {
        auto* platform = get_arduino_platform();
        previousDiscovery = platform->on_device_discovered;
        platform->on_device_discovered = &cloneDiscovery;
        previousDeviceConnected = platform->on_device_connected;
        platform->on_device_connected = &cloneConnected;
        previousDeviceDisconnected = platform->on_device_disconnected;
        platform->on_device_disconnected = &cloneDisconnected;
        discoveryHandler.callback = &discoveryEvent;
        hci_add_event_handler(&discoveryHandler);
        discoveryRegistered = true;
    }
    Serial.printf("BT_DIAGNOSTIC state=%d working=%u scan=%u classic=%u allowlist=%u "
                  "classic_seen=%lu lap=%06lx\n",
                  hci_get_state(), hci_get_state() == HCI_STATE_WORKING,
                  uni_bt_enable_new_connections_is_enabled(), uni_bt_bredr_is_enabled(),
                  uni_bt_allowlist_is_enabled(), static_cast<unsigned long>(classicDiscoveries),
                  static_cast<unsigned long>(currentInquiryLap));
    diagnosticQueued.store(false);
}

static void startInquiryMode(btstack_timer_source_t*) {
    gap_inquiry_set_lap(currentInquiryLap);
    uni_bt_enable_new_connections_unsafe(true);
    Serial.printf("INQUIRY_MODE lap=%06lx scanning=1\n", static_cast<unsigned long>(currentInquiryLap));
    inquiryModeQueued.store(false);
}

static void selectInquiryMode(void* context) {
    currentInquiryLap = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
    uni_bt_enable_new_connections_unsafe(false);
    gap_inquiry_stop();
    btstack_run_loop_remove_timer(&inquiryModeTimer);
    btstack_run_loop_set_timer_handler(&inquiryModeTimer, &startInquiryMode);
    btstack_run_loop_set_timer(&inquiryModeTimer, 1000);
    btstack_run_loop_add_timer(&inquiryModeTimer);
}

// The library never reaches "ready" for the profiled clone, so these are not expected to fire.
static void libraryConnected(ControllerPtr) { Serial.println("LIBRARY_CONNECTED (ready)"); }
static void libraryDisconnected(ControllerPtr) { Serial.println("LIBRARY_DISCONNECTED"); }

void setup() {
    Serial.begin(115200);
    Serial.printf("\nURR WROOM Bluetooth input diagnostic %s\n", VERSION);
    Serial.printf("Bluepad32=%s; input logging only\n", BP32.firmwareVersion());
    if (loadCloneProfile()) {
        cloneProfileEnabled.store(true);
        Serial.println("WII_PROFILE_RESTORED target_scoped=1");
    }
    controllerUartReady = ControllerLink::beginUart(controllerPort, controllerTx, controllerRx);
    Serial.printf("CONTROLLER_UART tx=%d rx=%d ready=%d baud=%d\n", controllerTx, controllerRx, controllerUartReady, ControllerLink::baud);
    BP32.setup(&libraryConnected, &libraryDisconnected);
    BP32.enableVirtualDevice(false);
    BP32.enableNewBluetoothConnections(true);
    diagnosticRequest.callback = &bluetoothDiagnostics;
    inquiryModeRequest.callback = &selectInquiryMode;
    cloneProfileRequest.callback = &enableCloneProfile;
    setupRequest.callback = &sendSetupStep;
    rumbleRequest.callback = &sendRumble;
    diagnosticQueued.store(true);
    btstack_run_loop_execute_on_main_thread(&diagnosticRequest);
    Serial.println("READY: ?=status d=BT l=LIAC g=GIAC s=rescan f=forget pairing keys w<address>=save Wii profile x=clear saved profile");
}

void loop() {
    const uint32_t now = millis();
    sendControllerFrame(now);
    pollHaptics(now);
    // Send the clone's setup steps, one at a time, on the Bluetooth thread.
    const uint32_t started = setupStartMs.load();
    const unsigned step = setupStep.load();
    if (started && step < SETUP_STEPS && now - started >= SETUP_DELAY_MS[step] && !setupQueued.exchange(true))
        btstack_run_loop_execute_on_main_thread(&setupRequest);

    // Report if an established stream goes quiet.
    if (inputReports > 0 && !streamStaleReported && now - lastReportMs > 1000) {
        streamStaleReported = true;
        Serial.printf("STREAM_STALE age_ms=%lu reports=%lu\n",
                      static_cast<unsigned long>(now - lastReportMs),
                      static_cast<unsigned long>(inputReports));
    }

    bool status = now - lastHeartbeat >= 5000;
    while (Serial.available()) {
        const char command = Serial.read();
        if (collectingTarget) {
            if (command == '\n') finishTargetCommand();
            else if (command != '\r') {
                if (targetLength < sizeof(targetText) - 1) targetText[targetLength++] = command;
                else targetOverflow = true;
            }
            continue;
        }
        if (command == 'w') {
            collectingTarget = true;
            targetLength = 0;
            targetOverflow = false;
            continue;
        }
        if (command == '?') status = true;
        if (command == 'x') forgetSavedCloneProfile();
        if (command == 'd' && !diagnosticQueued.exchange(true))
            btstack_run_loop_execute_on_main_thread(&diagnosticRequest);
        if ((command == 'l' || command == 'g') && !inquiryModeQueued.exchange(true)) {
            const uint32_t lap = command == 'l' ? GAP_IAC_LIMITED_INQUIRY : GAP_IAC_GENERAL_INQUIRY;
            inquiryModeRequest.context = reinterpret_cast<void*>(static_cast<uintptr_t>(lap));
            btstack_run_loop_execute_on_main_thread(&inquiryModeRequest);
        }
        if (command == 's') {
            BP32.enableNewBluetoothConnections(false);
            BP32.enableNewBluetoothConnections(true);
            Serial.println("SCAN_RESTART_REQUESTED");
        }
        if (command == 'f') {
            BP32.forgetBluetoothKeys();
            Serial.println("PAIRING_KEYS_FORGOTTEN");
        }
    }
    if (status) {
        lastHeartbeat = now;
        Serial.printf("STATUS ms=%lu reports=%lu last_report_age_ms=%lu heap=%u haptic_ok=%lu haptic_refused=%lu haptic_dup=%lu link_rejected=%lu\n",
                      static_cast<unsigned long>(now), static_cast<unsigned long>(inputReports),
                      static_cast<unsigned long>(inputReports ? now - lastReportMs : 0),
                      ESP.getFreeHeap(), static_cast<unsigned long>(hapticAcceptedCount),
                      static_cast<unsigned long>(hapticRefusedCount), static_cast<unsigned long>(hapticRequests.duplicates),
                      static_cast<unsigned long>(hapticRequests.rejected()));
    }
    delay(1);
}
