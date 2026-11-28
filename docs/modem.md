# SIM7600NA-H modem bring-up

The UART settings come from the working bench probe. ESP32-S3 UART1 uses
GPIO17 (TX to modem RX), GPIO18 (RX from modem TX), and 115200 baud, 8N1,
with flow control disabled. Use the existing modem power supply and common
ground.

## Component structure

- `components/modem/include/modem.h` exposes the transport API and result types.
- `components/modem/modem.c` owns the UART driver, parses complete CR/LF-delimited
  lines across reads, and handles one command at a time.
- `main/main.c` contains the board pin assignments and bench probes. Keep future
  modem feature logic above the transport, with board settings in the application.

One FreeRTOS task owns the handle. It calls `modem_command()` for synchronous
transactions and `modem_poll()` to service idle receive. Notification callbacks
run on the owner task during either call. Copy any line you need to retain and
return promptly. A future application with multiple clients can serialize their
requests through the modem owner task.

The component removes command echo, matches solicited payload using the caller's
prefix, and sends other complete lines to the notification callback. If a URC
shares the expected prefix, it is treated as payload. Finals supported by this
milestone are verbose `OK`, `ERROR`, `+CME ERROR:`, and `+CMS ERROR:`. The return
value reports the transport outcome. Check `result.final` for modem acceptance.
Response overflow is reported explicitly, and the parser still consumes the
final. The API covers single-line AT commands with text responses.

AT replies carry no transaction ID. After a timeout the transport keeps the
expired command pending, discards its late echo and matching payload, and
continues routing unrelated notifications. Its eventual final clears the
pending command. Until then new commands report `ESP_ERR_INVALID_STATE` and
nothing is sent. If the final never arrives, reestablish a known idle channel
by restarting both devices. UART overflow and framing faults also require
reinitialization. Command timeouts are measured after sending, with FreeRTOS
tick granularity on UART reads.

## Build and flash

From the repository root with ESP-IDF v6.1.1 activated:

```sh
idf.py --version
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

Use the ESP32's console port in place of `/dev/ttyACM0`. In the local EIM
installation the activation command is
`. "$HOME/.espressif/tools/activate_idf_v6.1.1.sh"`.
Exit the monitor with Ctrl+].

## Bench validation

1. Power the modem and let it boot, then reset the ESP32. Verify the UART1
   startup log and `AT final: OK`.
2. Watch the read-only status probes repeat at roughly five-second intervals.
   `+CPIN: READY` means the SIM is ready. A PIN or PUK response indicates that
   the SIM needs attention. The `LTE:` log summarizes registration, data
   context, and GPS fix status. For `+CSQ:`, 99 means the corresponding signal
   measurement is unavailable. With modem echo enabled, echoed commands
   should stay out of the unsolicited log. These observations verify SIM
   readiness and registration. Data service requires its own test.

3. Trigger a modem notification while the monitor is in the five-second idle
   interval. Use an incoming call to a voice-enabled SIM to produce `RING`,
   or observe startup notices such as `RDY` if your modem firmware emits them
   after the ESP32 has started. Verify an `Unsolicited:` log and continued
   successful `AT+CSQ` polling.
4. For the timeout test, power down the bench setup and disconnect the modem's
   TX-to-ESP32-RX path. Start the ESP32 again. Verify `AT: ESP_ERR_TIMEOUT`
   at roughly two seconds after transmission and subsequent
   `ESP_ERR_INVALID_STATE` reports. Power down, restore the wire, and restart
   both devices. Verify the results in step 1 again.
5. To verify interleaving and late-final handling, substitute a 3.3 V UART
   adapter or scripted modem for the SIM7600 on UART1. Reply to startup probes
   with `OK\r\n` for `AT`. Use the default build with SMS disabled. Reply to
   `AT+CGPS?` with `+CGPS: 1,1\r\nOK\r\n`. Reply to the recurring probes with
   `+CPIN: READY\r\nOK\r\n`, `+CEREG: 0,1\r\nOK\r\n`,
   `+CGACT: 1,0\r\nOK\r\n`, and `+CGPSINFO: ,,,,,,,,\r\nOK\r\n`.
   For the first `AT+CSQ`,
   send `+CS`, then `Q: 15,99\r\nRING\r\n`, then `OK\r\n` within two seconds.
   Verify the payload, separate unsolicited `RING`, and final. For the next
   `AT+CSQ`, delay its reply for three seconds. Verify that the call times out,
   its late payload and final are discarded, and the subsequent poll sends
   a fresh command that completes only after a fresh reply.

Record the modem firmware revision, observed results, and any unexpected
notifications alongside the hardware test.

See the [SIMCom AT command manual](https://download.mikroe.com/documents/datasheets/SIM7600_AT_Commands.pdf) for the full response formats.

## Recorded bench results

On November 20, 2026 the ESP32-S3 and SIM7600NA-H bench setup returned
`AT final: OK`, `+CPIN: READY`, and `+CEREG: 0,1` on repeated polls.
This verified SIM readiness and home LTE registration on that setup.
The modem firmware revision and carrier were unrecorded.

## Automatic SIM7600 recovery

UART0 diagnostics, status LEDs and the setup portal start before modem
initialization. The application task is the only AT UART owner. It attempts
one prompt reopen after losing an online modem and pauses five seconds between
failed attempts. A failed LTE registration or a missing GNSS fix does not
restart an otherwise responsive AT session. The modem comes online once
AT and SMS routing are ready, even if the GNSS engine repeatedly fails to
start. A GNSS query error is reported as unavailable and retried on the next
sample. A confirmed stopped engine is restarted in place. The owner gives a late AT final a bounded chance to
arrive before reconnecting, while the AT transaction guard stays active.

Reopening UART1 retains the outstanding transaction boundary. The application
waits for its final or a SIM7600 reboot indication before sending startup
probes. A delayed SMS prompt is canceled with ESC and the cancellation final
must arrive before normal commands resume. If the final, prompt or reboot
indication is lost, the application keeps the UART open when possible and
waits for positive evidence on later attempts. A timer alone cannot clear the
boundary. Recovery probes and escape acknowledgements also keep their own
outstanding final across subsequent retries. While the boundary is unknown,
SMS and GNSS remain unavailable and local services continue. A PPP worker that outlives its waiter retains ownership until it
signals completion after cleanup.

A genuine disconnect clears RAM-only SMS deliveries and acknowledgements.
Recovery reuses the authorization store and configures PDU mode, SMS routing
and GNSS on the recovered session. Portal bindings remain stable across retries.
Carrier registration and the data context are sampled again. The LTE session
code owns temporary PPP contexts.

A pending OTA image has 90 seconds from application startup to complete the
portal, AT, SMS and GNSS checks. An initialization attempt already in progress
can finish after the deadline, but its success cannot validate the image.
Boot-state errors are retried even if the modem is unavailable. Metadata
errors get up to three attempts, at least a second apart, with a fresh
rejection budget at the deadline. A successful write is read back before
completing validation or rebooting for rollback. For either an INVALID running
candidate or a candidate record lost during an attempted write, the app
reboots only when it can independently read the distinct selected slot's
VALID state and verify its image. If
metadata remains unreadable or no rollback target can be verified, local
recovery continues with PPP and OTA blocked. No automatic reboot is scheduled
in that state.

Before fresh rejection, the application resolves the peer from the same two
OTA records ESP-IDF 6.1.1 uses. It checks the peer's record and verifies the
image before writing INVALID to the current candidate. Rejection leaves both
records unchanged if that gate fails. These checks run in the application
and do not form an atomic transaction with flash or the bootloader. Power
loss before the write leaves the candidate pending. On the next boot, the
stock bootloader can mark that pending image ABORTED and select another
image under its own rules. A power loss during the write can tear the current
record. A reset in either case is outside the application's restart gate.

### Integrating the separate SMS OTA branch

When integrating PR #20, reconcile the overlapping application loop, SMS
control, component registration and modem/OTA fixture changes together.

1. Keep `sms_control_service` running when direct routing is temporarily
   disabled and `resume_at` is set. Allow its in-place CNMA recovery to run
   after the AT boundary clears. In particular, bypass the immediate
   `!sms_ready` disconnect while a routing retry is armed. Poll passively
   through its retry interval so a delayed CNMA final can retire the old
   transaction. Invoke the due SMS retry only on a clean AT boundary. A
   transport fault or an unresolved boundary at the retry deadline goes
   through full reconnect. Gate PPP, OTA staging and selection, and boot
   report submission on restored routing and ME reconciliation. Move pending
   OTA expiry and retirement out of the portion of `ota_update_poll` gated
   on SMS readiness. Keep expiry running through the hold and preserve local
   serial recovery as soon as the AT stream has a clean boundary.
2. On an actual reconnect, clear transient delivery and scan state, cancel
   the pending SMS OTA challenge or staged selection, and re-establish and
   verify direct CNMI routing. Reconcile the ME inbox with the existing
   consume-before-dispatch rule. Keep the authorization store and durable
   boot-report journal.
3. After PPP returns, restart at the top of the service loop so registration,
   GNSS, SMS routing and boot health are sampled on the returned UART before
   attempting the boot reporter.

The combined regression should arm an OTA request and a durable boot report,
inject a CNMA failure with a late final, and assert that the in-place retry
verifies CNMI without reopening UART or the user store. Cross the OTA
confirmation deadline while the routing retry is armed and verify that old
work expires without PPP, staging, or a boot report. Then simulate a true
modem reconnect with an owner cancellation in ME. Verify one consumption of
the stored message, continued owner/user authorization, and no stale OTA
selection. Complete a PPP handoff and keep the reporter blocked until a new
iteration verifies boot health, registration, GNSS and SMS routing on the
returned UART. Verify the report journal is consumed once, at the existing
submission boundary.

### Attended verification

1. After separate hardware approval, start with a provisioned, selected VALID
   image and capture UART0 logs. Leave modem power off at ESP32 startup. Verify
   local portal access, unknown LTE and an offline modem indicator. Power the
   modem and verify the same ESP32 boot reaches online, with SMS commands,
   LTE status and GNSS startup restored.
2. Repeat with modem power applied first and with both supplies applied
   together. During normal operation cycle modem power only. Verify one UART
   owner, unchanged ESP32 uptime and provisioning, and restored SMS and GNSS.
3. With AT still responding, induce loss of registration in a controlled bench
   setup. Verify the portal reports the registration state without repeatedly
   reinitializing the modem. Restore coverage and verify registration resumes.
4. On a separate, approved rollback trial with a verified fallback and backup,
   boot a pending candidate. Verify a modem that becomes ready within the
   health window permits validation. In a separate run hold the modem offline
   beyond the window and verify rollback. Restore modem power and verify the
   previous validated slot recovers without another manual reset.
