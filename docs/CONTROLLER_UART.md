# WROOM and S3 controller interface

Architecture chosen by the project owner on 2026-12-06. Frame details and the return pin are proposed for the first integration build.

## Responsibilities

| Board | Work |
| --- | --- |
| ESP32-WROOM-32U | Owns Bluetooth peers, pairing, reconnect, device-specific report decoding, axis calibration, button mapping, controller status and local haptic timing. Exposes the same stick and button state to the S3 for every supported controller profile. |
| ESP32-S3 | Owns screen, touch, mic, user interaction, bot profiles, telemetry, and each bot's protocol. Chooses when to request a local haptic effect. Bot operation requires separate receiver, arming, deadman and link-loss validation. |

## Bench connection

Use 3.3 V UART at 115200 baud, 8N1. The input leg in the hardware registry is WROOM GPIO17 TX to S3 GPIO7 RX (moved from GPIO18 on 2026-12-06 because the wire could not reach it; GPIO44 is the console line and must stay free) with common ground. Keep each board on its own USB supply during initial testing. Connect the signal after both boards are powered and disconnect it before powering either board down. Verify both header labels and ground before connecting. The screen, touch, microphone and programming consoles use their dedicated pins.

The return leg (haptic requests) is S3 GPIO14 TX to WROOM GPIO16 (UART2 RX), the same 115200 8N1 settings, chosen by the project owner on 2026-12-06 and recorded in the hardware registry as `button_link_tx`. Connect it after both boards are powered and disconnect it before powering either down. The full assembly needs a reviewed off-state power path so a UART output cannot feed an unpowered board.

## UART frames

Each frame uses two sync bytes, A5 5A, followed by version, type, sequence, payload length, payload, and CRC-8. The version starts at 1. CRC-8 uses polynomial 0x07 and initial value 0 over version through payload. Multibyte fields are little-endian. Receivers reject impossible lengths, unsupported versions and invalid CRCs and scan for the next valid frame. Separate direction-specific sequence counters advance with each transmitted frame.

| Type | Sender | Payload |
| --- | --- | --- |
| 0x01 controller state | WROOM | One flags byte, uint32 button mask, then four int16 axes in LX, LY, RX, RY order. Payload length 13. Flag bit 0 means fresh Bluetooth input. All other flags are reserved. |
| 0x02 haptic request | S3 | One effect ID. Proposed IDs are 0 stop, 1 short pulse, 2 double pulse and 3 long pulse. WROOM bounds every effect duration and deduplicates requests. |
| 0x03 haptic status | WROOM | Two bytes: the request sequence it answers, then the result. Results are 0 accepted, 1 unavailable (no fresh Bluetooth input), 2 invalid effect. Acceptance acknowledges a request handled by the WROOM. Physical motor motion is a separate observation. |

State updates at a proposed 100 Hz. Buttons are active high in the UART mask. Bits 0 to 16 in order are A, B, X, Y, D-pad Up/Right/Down/Left, L, ZL, R, ZR, L3, R3, Minus, Home, Plus. The normalized axes range from -1000 to +1000, centered at zero, with right and up positive. Power and SYNC are represented by controller connection behavior.

If Bluetooth input goes stale, the WROOM sends neutral state with freshness clear. If the S3 sees no valid advancing state sequence for 100 ms, it enters neutral with a stale status and accepts a new sequence after the timeout. Clearing the freshness bit also clears the S3 input immediately. Threshold and cadence are bench starting values.

Example state frame, sequence 0x2A, A pressed, LX +1000, LY -1000:

    a5 5a 01 01 2a 0d 01 01 00 00 00 e8 03 18 fc 00 00 00 00 21

Example request, sequence 0x30, one short pulse:

    a5 5a 01 02 30 01 01 bd

## Haptic behaviour (WROOM 0.1.20, S3 0.1.4)

- Effects: 0 stop, 1 short (200 ms), 2 double (200 ms on, 120 ms off, 200 ms on), 3 long (600 ms). The WROOM times every effect; the longest is 600 ms. The motor is on/off only, so strength comes from duration: 80 ms pulses (the first values) were felt but weak, per the owner.
- A request whose effect is not 0 to 3 is refused as invalid. A request while the Bluetooth input is not fresh is refused as unavailable. A new request replaces a running effect; stop cancels it.
- A request with the same sequence number as the last one is a duplicate: the effect is not replayed and the earlier status is sent again.
- If the Bluetooth input goes stale during an effect, the WROOM cancels it and turns the motor off.
- The motor is driven with Wii output report 0x10 (bit 0 is rumble). Status and request frames share each direction's sequence counter with the state frames.
- Bench use on the S3: tap the INPUT page to cycle short, double and long, or send `haptic 0` to `haptic 3` on the console. The footer shows HAPTIC OK, N/A, BAD or NO REPLY. `controller` prints the counters.

## Haptic capabilities

The GH-Wii U002 uses a single on/off motor. The owner felt a 250 ms one-shot pulse through its original driver during the 2026-12-06 bench test. Pattern duration and spacing are software choices. Additional controller models may expose separate motors or strength control through per-controller capabilities. Local timing, cancellation on link loss, and bounded effects belong in the WROOM.

## Integration sequence

1. Bring up the one-way input link and show all four axes, 17 buttons, and freshness on the S3. Confirm the existing screen, touch, mic and USB console under continuous reports.
2. Check duplicate and corrupt frames, WROOM reboot, Bluetooth disconnect, and UART interruption. Verify stale inputs clear on the S3 and a reconnect yields fresh state.
3. Qualify the return pin and link, then verify haptic requests, acknowledgements, cancellation and timing with the gamepad in hand.
4. Add the first bot using the S3-side controller state after separate receiver safeguards are tested.
