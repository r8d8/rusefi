# Work Report

## 2026-07-14 - Investigation: "Malformed Packet: packet length" in USB.pcapng

What was done:
- Analyzed USB.pcapng (USBPcap capture of the rusEFI ECU USB link, device address 7)
  using tshark to explain the "malformed packet" warnings.

Findings:
- Protocol hierarchy: 84926 frames, mostly USB mass storage (usbms/scsi) plus 2 CDC
  (usbcom) control frames. 23 SCSI frames + 1 URB frame flagged _ws.malformed.
- The 23 usbms malformed frames are ALL the same case: the device reply to
  SCSI Mode Sense(6) (opcode 0x1a). Wireshark message: "SCSI: length of contained
  item exceeds length of containing item".
- Root cause is a Wireshark dissector strictness issue, NOT bad wire data. The 16-byte
  reply is self-consistent:
      0f 00 00 00  08 0a 00 00 00 00 00 00 00 00 00 00
  Mode Data Length=15 (=total-1), Caching mode page (0x08) with PageLength=0x0a=10.
  SBC-2 mandates the Caching page be 0x12=18 long (20-byte page); rusEFI emits a valid
  but non-standard SHORT caching page. Wireshark decodes the full 20-byte layout, reads
  past the 16-byte buffer, and raises the exception. Windows accepts it -> device works.
- Response is hardcoded in ChibiOS-Contrib USB-MSD SCSI target (os/hal/src/hal_usb_msd.c,
  submodule not checked out locally), driven by
  firmware/hw_layer/mass_storage/mass_storage_device.cpp.
- Frames 27759-27772 "USBPcap did not recognize URB Function code" are a USBPcap capture-
  driver limitation, unrelated to rusEFI traffic.

Decisions:
- Classified as cosmetic; no code change made. Not a functional defect.

Validation:
- tshark -z io,phs, per-frame -V dissection, and raw -x hex confirmed the byte layout
  and that all 23 malformed frames share the Mode Sense(6) cause.

Open follow-ups:
- Optional cleanup if the warning ever matters: set the Caching mode page length to 0x12
  and pad the page to the full 20 bytes, or drop the caching page from the Mode Sense
  reply. Lives upstream in ChibiOS-Contrib hal_usb_msd.c.

## 2026-07-14 - SD ECU<->PC switch soak sandbox + USB CDC link-drop investigation

What was done:
- Created a headless soak sandbox SdEcuPcCycleSandbox in the :ui test subproject
  (java_console/ui/src/test/java/com/rusefi/SdEcuPcCycleSandbox.java), modeled on the
  purple-gateway SdPcToEcuSwitchSandbox. It cycles the SD card ECU/logging <-> PC/MSD 10
  times, 20s dwell per mode, confirming each switch via the sd_present / sd_logging_internal
  / sd_msd output channels, and reports a pass/fail tally. Added Gradle task :ui:runSdCycle.
- Initialized two uninitialized git submodules required by the Java build:
  java_console/peak-can-basic (missing peak.can.basic.* -> :ecu_io compile fail) and
  java_console/luaformatter (missing neoe.formatter.lua -> :ui compile fail).

Result of the run (COM149, purple-gateway fw, USB-powered only / no +12V):
- Cycle 1 fully succeeded BOTH directions. PC/MSD->ECU no longer hits FR_DISK_ERR: firmware
  logged "SD: switched from PC/MSD to ECU/logging" and opened log file re_10.mlg; status bits
  confirmed sd_logging_internal=1.
- ~1.5s after the ECU switch the host CDC serial link dropped:
  "output channels: executeCommand failed: java.io.IOException: write failed: wrote 0 but
  expected 11", COM149 closed. Never recovered, so cycle 2's first command got no response and
  the soak aborted at 1/20. Sandbox behaved correctly - it detected and reported the drop.

Root cause (investigated, code-evidenced):
- CDC console and USB mass storage are interfaces on ONE composite USB device (USBD1). The
  config descriptor is fixed at 3 interfaces - MSD IF0 + CDC-control IF1 + CDC-data IF2, 98
  bytes (usbcfg.cpp DESCRIPTOR_SIZE/NUM_INTERFACES). MSD is always present in the enumerated
  descriptor whenever HAL_USE_USB_MSD is built in.
- The SD mode switch does NOT re-enumerate or reconfigure USB. attachMsdSdCard /
  deattachMsdSdCard (mass_storage_init.cpp) merely hot-swap LUN1's backing block device
  between the real SD card and the null device ND1 on the already-running MSD controller.
- Causal chain: PC/MSD->ECU calls deattachMsdSdCard() which swaps LUN1 (SD card -> ND1) while
  Windows still has that mass-storage volume mounted -> the medium vanishes under the mounted
  volume -> the Windows usbstor stack resets/re-enumerates the whole composite device to
  recover -> firmware gets USB_EVENT_RESET/SUSPEND, whose handler calls sduSuspendHookI(&SDU1)
  (usbcfg.cpp:446), tearing down the CDC channel -> host CDC write returns 0, COM149 drops.
- It is host-side (write wrote 0 = port handle invalidated), not a firmware stall: the switch
  completed cleanly, logging started, and the device kept emitting messages up to the drop.

Remediation directions (not implemented - investigation only):
- Don't swap the MSD LUN to a dead null device under a mounted volume. Instead present a stable
  medium or return SCSI "not ready / medium not present" (unit attention) so Windows performs an
  orderly media-eject rather than treating it as a device fault and resetting the port.
- Or signal proper SCSI medium-removal / unit-attention before switching so the host dismounts
  cleanly.
- Host-side, for a true 10x soak: reconnect LinkManager after each switch (treat the CDC drop
  as expected re-enumeration). The current sandbox intentionally reports it instead.
- The existing USB.pcapng capture can confirm the host-issued bus reset around a mode switch.

Validation:
- ./gradlew :ui:compileTestJava BUILD SUCCESSFUL after submodule init.
- ./gradlew :ui:runSdCycle exercised against real hardware; full log captured.

Open follow-ups:
- Decide remediation approach (firmware SCSI media-eject vs host-side reconnect).
- Consider gating: the soak cannot complete 10 cycles over one connection until the CDC drop is
  addressed.

## 2026-07-14 - SD indicator/output-channel name reuse between SdEcuPcCycleSandbox and .ini

What was done:
- Removed the duplicated magic strings sd_present / sd_logging_internal / sd_msd that existed
  independently in output_channels.txt (bit field names), tunerstudio.template.ini (6 indicator
  expressions) and SdEcuPcCycleSandbox.java (SensorCentral lookups). They now flow from a single
  source of truth via the existing code generation.

Change inventory:
| File                                                        | Change                                                          |
|-------------------------------------------------------------|-----------------------------------------------------------------|
| firmware/integration/rusefi_config_shared.txt               | new OUTPUT_CHANNEL_SD_PRESENT / _SD_LOGGING_INTERNAL / _SD_MSD quoted defines |
| firmware/console/binary/output_channels.txt                 | the 3 SD bit fields renamed to @#OUTPUT_CHANNEL_SD_...#@ references |
| firmware/tunerstudio/tunerstudio.template.ini               | 6 indicator lines reference @#OUTPUT_CHANNEL_SD_...#@           |
| java_tools/.../ReaderStateImpl.java (config_definition_base)| handleBitLine now applies variable substitution to the bit name (comment stays templated, matching plain-field parsing) |
| java_tools/.../ConfigFieldParserTest.java                   | new testBitNameViaVariableReference                             |
| java_console/.../SdEcuPcCycleSandbox.java                   | uses VariableRegistryValues.OUTPUT_CHANNEL_SD_* constants       |
| java_tools/version/.../UiVersion.java                       | CONSOLE_VERSION -> 20260714                                     |

Key decisions and why:
- Constants live in rusefi_config_shared.txt because it is prepended by BOTH pipelines that need
  them: gen_config_common.sh (template .ini + VariableRegistryValues.java) and the LiveData.yaml
  output_channels entry (LiveDataProcessor parsing output_channels.txt).
- Used the existing @#NAME#@ quote-stripping substitution (same as TS_HELLO_COMMAND usages) so the
  quoted define yields a bare identifier in struct field names and { } indicator expressions while
  generating a proper Java String constant.
- handleBitLine substitution was narrowed to the name part only: applying it to the whole line
  expanded @@...@@ comment templates at parse time, which changed engine_state_generated.h
  (clutchDownState comment). The narrowed version keeps every generated artifact byte-identical.
- Did not resurrect the deleted generated TsOutputs.java (removed in #6711); defines + existing
  VariableRegistryValues generation is the sanctioned mechanism.

Validation:
- ./gradlew :config_definition:test :config_definition_base:test green including the new test.
- gen_live_documentation.sh + gen_config_board.sh f407-discovery: all generated outputs
  (output_channels_generated.h, live_data_fragments.ini, data_logs.ini, board .ini indicator
  lines) byte-identical to committed state; only VariableRegistryValues.java gains the 3 new
  String constants. Board-generated .h/.ini signature/date churn reverted (CI regenerates).
- ./gradlew :ui:compileTestJava BUILD SUCCESSFUL with the sandbox on the generated constants.

Open follow-ups:
- Other magic output-channel names shared between java_console and .ini (e.g. sd_error,
  sd_formating, sd_active_wr/rd) could adopt the same pattern when java code starts using them.

---

## 2026-07-14 - N52 preset: bake in TPS/PPS calibration from reference tune

What: Ported TPS + PPS calibration out of the "super N52" TunerStudio tune (CurrentTune.msq)
into the `bmwN52()` engine preset in `firmware/config/engines/bmw.cpp`, so a fresh N52 selection
ships with the real throttle-body/pedal calibration instead of raw defaults.

| Field(s)                                                   | Source (msq, volts) | Stored as |
|------------------------------------------------------------|---------------------|-----------|
| tpsMin / tpsMax                                            | 4.545 / 0.58        | 10-bit ADC via convertVoltageTo10bitADC |
| tps1SecondaryMin / tps1SecondaryMax                       | 0.75 / 4.72         | 10-bit ADC via convertVoltageTo10bitADC |
| throttlePedalUpVoltage / throttlePedalWOTVoltage          | 0.625 / 2.230       | float volts (verbatim) |
| throttlePedalSecondaryUpVoltage / ...WOTVoltage           | 0.947 / 4.197       | float volts (verbatim) |

Key decisions:
- Used shared helpers setTPS1Calibration()/setPPSCalibration() (defaults.h), matching subaru.cpp.
- TPS stored as 10-bit ADC counts (not volts): wrapped msq volts in convertVoltageTo10bitADC
  (= volts*200). PPS stored as float volts, copied through directly. This units split is the main
  porting hazard and is now documented.
- Skipped tps2* fields: msq had them at defaults (0/5, 5/0); N52 runs a single dual-sensor throttle.
- Added #include "defaults.h"; convertVoltageTo10bitADC comes transitively via pch.h.

Docs: new docs/AI/engine_presets.md documents the canned-tune/preset process end to end
(enum -> engine_type_impl.cpp dispatch -> config/engines setup fn), the TPS-vs-PPS units gotcha,
and a step-by-step msq->preset porting recipe.

Validation: static review only - mirrors the established subaru.cpp calibration pattern; all
referenced helpers are declared in the included headers. No generated files touched (presets are
plain code, no gen_config step).

Open follow-ups:
- Confirm on hardware that a defaults-reset N52 reads plausible TPS
---

## 2026-07-14 - N52 preset: bake in TPS/PPS calibration from reference tune

What: Ported TPS + PPS calibration out of the "super N52" TunerStudio tune (CurrentTune.msq)
into the bmwN52() engine preset in firmware/config/engines/bmw.cpp, so a fresh N52 selection
ships with the real throttle-body/pedal calibration instead of raw defaults.

| Field(s)                                           | Source (msq, volts) | Stored as |
|----------------------------------------------------|---------------------|-----------|
| tpsMin / tpsMax                                     | 4.545 / 0.58        | 10-bit ADC via convertVoltageTo10bitADC |
| tps1SecondaryMin / tps1SecondaryMax                | 0.75 / 4.72         | 10-bit ADC via convertVoltageTo10bitADC |
| throttlePedalUpVoltage / throttlePedalWOTVoltage   | 0.625 / 2.230       | float volts (verbatim) |
| throttlePedalSecondaryUpVoltage / ...WOTVoltage    | 0.947 / 4.197       | float volts (verbatim) |

Key decisions:
- Used shared helpers setTPS1Calibration()/setPPSCalibration() (defaults.h), matching subaru.cpp.
- TPS stored as 10-bit ADC counts (not volts): wrapped msq volts in convertVoltageTo10bitADC
  (-> volts*200). PPS stored as float volts, copied through directly. This units split is the
  main porting hazard and is now documented.
- Skipped tps2* fields: msq had them at defaults (0/5, 5/0); N52 runs a single dual-sensor throttle.
- Added #include "defaults.h"; convertVoltageTo10bitADC comes transitively via pch.h.

Docs: new docs/AI/engine_presets.md documents the canned-tune/preset process end to end
(enum -> engine_type_impl.cpp dispatch -> config/engines setup fn), the TPS-vs-PPS units gotcha,
and a step-by-step msq->preset porting recipe.

Validation: static review only - mirrors the established subaru.cpp calibration pattern; all
referenced helpers are declared in the included headers. No generated files touched (presets are
plain code, no gen_config step).

Open follow-ups:
- Confirm on hardware that a defaults-reset N52 reads plausible TPS%/pedal% before user tuning.
---

## 2026-07-15 - SD card logging: overview doc + code comments (f_expand logic)

What: Documented the SD card logging subsystem and annotated its three core source files.

| File | Change |
|-------------------------------------------------------|--------------------------------------------|
| docs/AI/sd_card_logging.md (new)                       | End-to-end overview: SD thread mode state machine (IDLE/ECU/PC/UNMOUNT/FORMAT, all transitions via IDLE), .mlg vs .teeth loggers, FileBufferedWriter path, f_expand pre-allocation, file naming, status channels, console commands |
| firmware/hw_layer/mmc_card.cpp                         | Expanded LOGGER_MAX_FILE_SIZE, f_expand and f_truncate comments; doc pointer in file header |
| firmware/console/binary_mlg_log/binary_mlg_logging.cpp | File-header overview (MLG v2 layout, who owns file lifecycle); comments on writeFileHeader/writeSdBlock/writeSdLogLine/resetFileLogging |
| firmware/console/binary/tooth_logger.cpp               | Comment on freeBuffers/filledBuffers multi-buffering (BigBuffer, interrupt producers -> TS/SD consumers); ToothLoggerWriter() contract incl. 3s idle timeout -> new file |
| CLAUDE.md                                              | Added sd_card_logging.md to Deep Dive AI Guidance list |

Key facts captured (the f_expand logic in particular):
- sdLoggerCreateFile() pre-allocates each log file to 32Mb with f_expand(fd, size, opt=1)
  (allocate-now, contiguous; FF_USE_EXPAND=1 in firmware/ext/FatFS/ffconf.h). All FAT
  updates happen up-front, so writes inside the pre-allocated area never touch FAT
  structures -> sudden power loss loses buffered data but not the filesystem.
- f_expand failure (fragmented card) is deliberately non-fatal: FatFS falls back to
  cluster-by-cluster growth, logging works without the corruption protection.
- sdLoggerCloseFile() f_truncate()s back to actual size; a power-lossed file stays 32Mb
  with trailing garbage.
- Both loggers share sdLoggerCreateFile() (so .teeth files are pre-allocated too) but
  only sdLoggerMlg() enforces the 32Mb rollover cap.

Validation: comment/doc-only changes, no code touched; facts verified against source
(mmc_card.cpp, file_writer.h, ffconf.h FF_USE_EXPAND=1, tooth_logger.cpp, sd_log_trigger.h).

Open follow-ups: none.

## 2026-07-15 - Lua scripting API: categorized hook inventory doc

What: Reviewed every custom Lua method registered around lua_hooks.cpp and documented
them in a new docs/AI/lua_scripting.md, grouped into 11 categories.

| File | Change |
|-------------------------------|--------------------------------------------------------|
| docs/AI/lua_scripting.md (new) | Full inventory of Lua hooks by category: input reads, virtual sensors, virtual switches, closed-loop trims, cut/disable controls, PWM/DAC outputs, CAN, config/calibration access, state queries, luaaa helper classes, framework/test hooks; plus registration-site map, indexing conventions, build-flag gating, and an "adding a new hook" recipe |
| CLAUDE.md | Added lua_scripting.md to the Deep Dive AI Guidance list |

Key decisions / findings:
- Registration is spread over four files: lua_hooks.cpp (bulk + luaaa classes),
  lua_hooks_util.cpp (print/interpolate/find*/mcu_standby), lua.cpp (setTickRate,
  onTick dispatch), lua_can_rx.cpp (onCanRx dispatch, global_can_data workaround).
  lua_hooks_ext.cpp is an empty extension point; boardConfigureLuaHooks() is a weak
  board hook with no in-tree overrides.
- Documented the mixed indexing convention explicitly: 1-based (HUMAN_OFFSET) for
  TS-facing entities (CAN bus, curves, tables, TS buttons, gauges), 0-based for
  sensor indices, PWM channels, aux digital inputs, vin().
- Documented flash-saving exclusions (#if !defined(STM32F4) group) and the
  DISABLE_LUA_* / WITH_LUA_* opt-out macros.
- setTickRate code clamps 1..2000 Hz while its comment says 1..200 - doc records
  the code behavior (comment discrepancy left in source, not a functional issue).

Validation: doc-only change; every listed hook, guard macro and constant
(LUA_PWM_COUNT=8, LUA_GAUGE_COUNT=8, LUA_DIGITAL_INPUT_COUNT=8, LUA_BUTTON_COUNT=10,
CMD_BURNCONFIG="burnconfig") verified against source via grep/read of the four
registration files, lua_pid.h and rusefi_config.txt.

Open follow-ups:
- lua.cpp setTickRate comment ("Limit to 1..200 hz") disagrees with clampF(1, x, 2000).
- lua_hooks.cpp has a commented-out hasCriticalReportFile hook referencing issue #7291.

## 2026-07-17 - loss-of-cdc.pcapng analysis: one-shot composite reset from pre-capture MSD wedge

What: Analyzed loss-of-cdc.pcapng (repo root, USBPcap, 24.6 s, captured 2026-07-17
12:25 - i.e. the day AFTER the #9860 fix series landed) against the recent
mass_storage changes. Goal: confirm/refute whether the CDC drop mechanism from
issue #9860 is still present.

Devices in capture: address 21 = the ECU (VID 0483:5740, composite MSD+CDC),
address 22 = PEAK PCAN-USB adapter (19.9k of the 22k packets - unrelated noise).

Timeline (t = seconds from capture start):
- t=0..10.8: ZERO MSD traffic from the ECU. A healthy medium-less device gets
  ~1 Hz Test Unit Ready polls (visible later in this same capture), so at capture
  start usbstor already had one command in flight that never completed - the MSD
  side was already wedged/stuck before the capture began.
- t=7.79: host opens the COM port (GET/SET LINE CODING burst); CDC request/reply
  traffic (TS-style 7/11-byte commands, 1024-byte replies) runs cleanly for 3 s.
- t=10.847: usbstor ~20 s give-up timer fires -> all-endpoint cancel storm on the
  ECU: 10 URBs with USBD_STATUS_CANCELED (0xc0010000) - MSD bulk-IN 0x81 (the
  stuck data/CSW read, pending since before capture start), CDC data 0x82/0x02,
  CDC interrupt 0x83, plus control. This is the loss-of-CDC moment.
- t=10.883: host immediately retries line coding - those control URBs are
  canceled too (device still resetting).
- t=11.03..11.05: MSD recovers: Test Unit Ready on LUN0 and LUN1 -> Check
  Condition -> Request Sense (Good) -> Mode Sense(6) (the known-cosmetic
  "malformed" short caching page). Both LUNs report medium-not-present.
- t=11.28: CDC port re-opens at USB level (line coding OK) but NO data traffic
  follows - the app-level session was dead, host serial layer sat in its ~10 s
  timeout.
- t=12..24.5: clean steady state: 1 Hz TUR polls per LUN, no stalls, no babble,
  no further cancels or resets.
- t=20.79: app fully reconnects (line coding + control line state), TS-style
  traffic resumes. Total user-visible CDC outage: ~10 s (10.85 -> 20.79).

Reading vs the 2026-07-16 fix series (298162eb075..68e7d77c042, all in
firmware/hw_layer/mass_storage/):
- 298162eb0/8a515546c (MSD diag #9838): sdinfo diagnostics incl. per-opcode
  in-flight timer.
- e1feee380 (isCommandAbandoned #9861): 10 s data-phase timeouts on all SCSI
  transfers + CSW via msdUsb*Timeout helpers -> wedged thread self-recovers,
  re-arms bulk-OUT.
- 12b613c59 (#9864): LUN detach now synchronizes with in-flight command
  (m_lunMutex held around scsiExecCmd+CSW) -> kills the SPI double-waiter
  deadlock from the SD mode switch.
- 04331c28f (#9866) + 68e7d77c0 (uaefi): medium-less data-IN commands answered
  with ZLP instead of STALL -> no EP0 clear-halt round-trip near CDC traffic.
The capture is consistent with the fixes WORKING as designed for the recurring
part: exactly ONE reset (the tail of a wedge that began ~9 s before capture,
matching usbstor's ~20 s timer), then 13.5 s of clean behavior with no repeat
reset - the old signature was a reset every ~20 s.

Remaining gap (why one reset still happens): the firmware 10 s data-phase
timeout releases the MSD *thread*, but leaves the *host's* pending IN URB
hanging - firmware just returns to CBW wait and never completes/STALLs the
IN transfer the host is still waiting on. usbstor therefore still escalates to
a full composite reset once, taking CDC down with it. A full fix would complete
the host's data phase on timeout (e.g. STALL the IN endpoint so the host gets
an immediate error -> clear-halt -> CSW path) instead of leaving the URB
pending. Caveat: cannot verify from the capture which firmware build was
flashed or which opcode wedged (the CBW predates the capture); console sdinfo
counters (data-phase timeouts / no-data ZLPs) on the connected unit would
distinguish "fixed firmware, host-side URB gap" from "stale firmware".

Validation: tshark 3.6.2 field-level analysis (usb.usbd_status, endpoints,
SCSI dissection); code cross-checked at HEAD (mass_storage_device.cpp timeout/
ZLP/mutex mechanisms present).

Open follow-ups:
- On data-phase timeout, also complete the host-visible transfer (STALL data-IN
  or arm+flush) so usbstor never needs its 20 s reset - would remove the single
  remaining CDC drop.
- Confirm via sdinfo on hardware whether the flashed build has the 07-16 fixes
  and whether data-phase timeout counters tick.

## 2026-07-17 - MSD data-phase timeout: close the command host-side (stall + phase-error CSW)

What: Implemented the follow-up from the loss-of-cdc.pcapng analysis (previous
entry). Before this change, a data-phase timeout only freed the MSD *thread*
(e1feee380 #9861); the *host's* pending URB was left hanging and the CSW was
skipped, so usbstor still escalated to one full composite-device reset per
wedge - taking the CDC console down for ~10 s each time.

| File | Change |
|----------------------------------------------------|----------------------------------------|
| firmware/hw_layer/mass_storage/mass_storage_device.cpp | ThreadTask: split the abandoned-command check. BOT reset still skips the CSW (host is not expecting one). Data-phase timeout now STALLs the data endpoint in the CBW's direction (usbStallTransmitI/usbStallReceiveI) and then sends a CSW with CSW_STATUS_PHASE_ERROR and honest residue. sendCsw() now returns whether the host read the CSW; sdinfo prints "N data-phase timeouts (M closed by CSW)" |
| firmware/hw_layer/mass_storage/mass_storage_device.h | sendCsw() -> bool; new m_timeoutCswDeliveredCount counter |

Key decisions and why:
- STALL is the BOT-sanctioned "cannot complete this data phase" signal: a host
  still waiting on its data URB completes it with an error immediately (well
  before usbstor's ~20 s give-up), does a clear-halt on this one endpoint, and
  collects the CSW - recovery stays class-level on the MSD interface, the CDC
  endpoints never notice. A host that already canceled its URBs ignores the
  stall and resets anyway - no worse than before.
- Arming the CSW while the endpoint is still stalled is the exact sequence the
  pre-ZLP medium-less path used (04331c28f), already validated on Windows
  hardware (STALL -> clear-halt -> CSW observed on the wire).
- CSW_STATUS_PHASE_ERROR rather than FAILED: after a broken data phase the
  transport has genuinely lost sync; phase error makes the host run Bulk-Only
  Reset Recovery (class request + clear both halts), fully resynchronizing
  data toggles without any port-level reset. The existing onBulkOnlyResetIsr
  path handles that request.
- Safe to stall: all three msdUsb*Timeout helpers clear the endpoint's
  active flag on timeout, so usbStall*I (which refuses while a transfer is
  active) always takes effect by the time ThreadTask runs the recovery.
- The no-data-ZLP timeout path intentionally keeps its plain 'continue': a
  host that will not even take a zero-length packet is gone from the data
  phase entirely; its next action is a new CBW (accepted normally) or a reset.

Validation: uaefi firmware build (see below). No unit-test coverage exists for
this path (EFI_PROD_CODE + HAL_USE_USB_MSD only). Hardware validation plan:
reproduce the wedge (host abandons a command mid-data-phase), then check
1. sdinfo shows "closed by CSW" ticking together with data-phase timeouts,
2. a capture shows STALL -> clear-halt -> CSW(phase error) -> BOT reset
   instead of the all-endpoint cancel storm,
3. the CDC console stays connected across the event.

Open follow-ups:
- Wedges *below* the USB layer (e.g. blkRead stuck on a dying SD card) are
  still uncovered: no timeout wraps lib_scsi's block-device calls, so such a
  wedge never reaches the new recovery path (lib_scsi is in ChibiOS-Contrib).
- The loss-of-cdc.pcapng pre-capture wedge could not be attributed (stale
  firmware vs blkRead wedge); confirm the flashed build via sdinfo counters.

## 2026-08-01 - Decouple VE Analyze from the STFT display scale

What: Restored zero-based STFT presentation without changing the 100-based
correction contract required by TunerStudio VE Analyze. PR #9657 changed the
STFT translation from -1.0 to -100; under TunerStudio's `(raw + translate) *
scale` conversion, a neutral raw multiplier of 1.0 became -9900 percent. The
derived `100 + stftCorrection1` channel then supplied -9800 instead of 100 to
VE Analyze, causing it to remove fuel.

| File | Change |
|----------------------------------------------------|----------------------------------------|
| firmware/controllers/algo/engine_state.txt | Restore STFT display metadata to scale 100, translation -1.0, so raw 0.9/1.0/1.1 displays as -10/0/+10 percent |
| firmware/tunerstudio/tunerstudio.template.ini | Feed `egoCorrectionForVeAnalyze` directly from `Gego`, the existing 100-neutral STFT output channel |
| java_tools/configuration_definition/src/test/java/com/rusefi/test/VeAnalyzeCorrectionTest.java | Regression coverage for zero-neutral display and independence of the VE Analyze channel |
| java_tools/version/src/main/java/com/rusefi/UiVersion.java | Bump console version to 20260801 as required for Java changes |

Key decisions and why:
- Reused `Gego` instead of adding another live-data field. `status_loop.cpp`
  already publishes it as `100 * stftCorrection[0]`, so this avoids output
  layout churn and keeps the machine-facing 100-neutral contract explicit.
- Kept the user-facing `stftCorrection` channels zero-neutral and independent
  from AutoTune. Gauge scale or translation changes can no longer alter the
  correction consumed by VE Analyze.
- No persistent calibration field or generated file is part of the change, so
  existing tunes require no migration.
- LTFT behavior is intentionally unchanged in this unit of work. Stored LTFT
  correction still affects delivered fuel without being represented in the VE
  Analyze correction channel; that requires a separate policy change and test.

Validation:
- Regression test first failed on the old code: raw 0.9 displayed as -9910
  instead of -10, and VE Analyze still referenced the visual STFT channel.
- The same test passes after the fix.
- `gradlew.bat :config_definition:test` passes.
- Clean uaefi `make -B -j12 ini` generation passes. The generated INI contains
  `stftCorrection1/2` with `100.0, -1.0`, keeps `Gego` at scale 0.01, and emits
  `egoCorrectionForVeAnalyze = { Gego }`; both VE Analyze and WUE Analyze use
  that alias.

Open follow-ups:
- Define and test the LTFT policy during AutoTune (disable application, require
  applying/resetting learned trims, or introduce an explicit tuning session).
- Decide how a future bank-2-aware VE Analyze correction should select/combine
  STFT banks; this change preserves the existing bank-1 behavior.

## 2026-08-13 - Console logs the real build date instead of the 1969 epoch (#6836)

What: The console and the updater logged
"Compiled Wed Dec 31 19:00:00 EST 1969" instead of a build timestamp.

Root cause: `rusEFIVersion#classBuildTimeMillis` handled the `jar:` protocol by
chopping the "file:" prefix off the URL path with `path.substring(5, ...)`.
That path is percent-encoded, so any installation directory containing a space
produced a file name with a literal `%20`, a file which does not exist, and
therefore `lastModified() == 0`. `new Date(0)` then rendered the epoch.

Reproduced exactly, with the jar URL shape of a bundle installed under
"Program Files":

    current  -> C:\Program%20Files\Purple%20Updater\console\rusefi_console.jar
    exists   -> false, lastModified=0
    printed  -> Wed Dec 31 17:00:00 MST 1969
    fixed    -> C:\Program Files\Purple Updater\console\rusefi_console.jar

The same encoding bug also affected the "Source ..." line logged by
`Autoupdate#main`, which is where it first showed up in the #10000 log.

| File | Change |
|-------------------------------------------------------|--------------------------------------------------|
| java_console/shared_io/.../rusEFIVersion.java | New `jarFileOf` parses the jar URL as a URI; new `classBuildTimeString` renders "unknown" rather than the epoch |
| java_console/ui/.../Launcher.java | Use `classBuildTimeString()` |
| java_console/autoupdate/.../Autoupdate.java | Use `classBuildTimeString(Class)`; `toURI()` for the "Source" log line; bump AUTOUPDATE_VERSION |
| java_tools/proxy_server/.../Monitoring.java | Use `classBuildTimeString()` |
| java_console/shared_io/src/test/.../RusEfiVersionTest.java | 7 cases: encoded path, plain path, encoded file name, missing separator, malformed URL, relative URL, no-epoch contract |

Key decisions and why:
- Two separate defects, both fixed. Decoding the path makes the timestamp
  correct for the overwhelming majority of installs; rendering "unknown"
  covers the cases where the timestamp genuinely cannot be determined, so the
  log never again claims a 1969 build.
- `jarFileOf` is a package-visible pure function taking the URL path as a
  string, so the tests cover both the encoded and the malformed cases without
  building a jar or touching the class loader. No reflection.
- `jarFileOf` returns null instead of throwing. `new File(URI)` rejects
  relative and opaque URIs with `IllegalArgumentException`, and a logging
  helper must never be the reason startup fails.
- Removed the now-unused `java.util.Date` imports from the two call sites that
  no longer construct a Date.

Validation:
- Old and new path resolution compared side by side on the "Program Files"
  URL shape; the old one reproduces the issue's literal 1969 string.
- `gradlew :shared_io:test :autoupdate:test :ui:shadowJar :proxy_server:compileTestJava`
  green, 7 new tests among them.
- Not exercised by launching an installed bundle from a spaced path - verified
  at the unit level and by the side-by-side reproduction only.

## 2026-08-24 - Units-expression migration gap: minimal GREEN coverage

What was done:
- Added java_console/io/src/test/java/com/rusefi/maintenance/migration/
  UnitsExpressionMigrationTest.java - 4 JUnit5 tests, all GREEN against
  current behavior, documenting the bug that lost a Harley hd81 customer's
  VE/ignition load axes during the Kansas -> Lima firmware update: the
  customer's 20..180 bins were silently replaced by the new defaults
  (10..160 / 21..120).
- Root cause under test: IniFieldMigrationUtils.checkIfUnitsCanBeMigrated
  compares RAW unevaluated TS units strings. Lima changed units from
  Kansas's `{bitStringValue(fuelUnits, fuelAlgorithm) }` (veLoadBins) /
  literal `Load` (ignitionLoadBins) / literal `kPa` (boostCutPressure) to
  new `{bitStringValue(...)}` expressions for kPa/psi display support; the
  strings differ textually while the physical unit (kPa) is unchanged, so
  DefaultTuneMigrator refuses with "WARNING! Field `...` cannot be updated
  because its units are updated" and the tuned value is dropped.

Key decisions and why:
- Tests parse the VERBATIM hd81 Kansas/Lima ini lines through the
  production tokenizer (RawIniFile.Line -> ArrayIniField/ScalarIniField
  .parse) rather than passing hand-written unit strings - this pins the
  actual contract: splitTokens strips quotes (`"Load"` -> `Load`) but keeps
  `{...}` expressions raw and whole (spaces, trailing ` }` included), which
  is exactly what reaches the comparison in the updater flow (both tunes
  come from CalibrationsInfo.generateMsq; TS-saved .msq files carry
  EVALUATED units and do NOT reproduce the bug).
- assertFalse() calls are marked as bug-documenting: flip to assertTrue()
  when checkIfUnitsCanBeMigrated learns to evaluate or tolerate expression
  units. A control test shows identical expressions still migrate.
- Placed in the io module (":ecu_io" in gradle) next to the code under
  test; the end-to-end board-level RED repro already lives in fw-iws
  (java-tests/board-specific-tests KansasLimaMigrationTest, see that
  repo's docs/report.md 2026-08-24 fourth entry).

Validation:
- ./gradlew :ecu_io:test --tests '*UnitsExpressionMigrationTest*' - 4/4
  pass (JUnit XML confirms all 4 testcases executed, 0 failures).

Open follow-ups:
- Implement the fix in checkIfUnitsCanBeMigrated (evaluate/ignore `{...}`
  expression units, ideally with a same-evaluated-unit check), then flip
  the three assertFalse() to assertTrue() and un-RED the fw-iws
  KansasLimaMigrationTest.

## 2026-08-24 - Fix: TS `{...}` expression units no longer block tune migration

What was done:
- Fixed checkIfUnitsCanBeMigrated (java_console/io/.../migration/
  IniFieldMigrationUtils.java): if either side's units string is a TS
  `{...}` expression (trimmed string starts with `{`), the units check
  passes. Expressions reach the migrator unevaluated, so the same
  physical unit can be spelled as a literal in one ini and as an
  expression in the other (or as two different expressions) - a raw
  string mismatch involving an expression says nothing about the
  physical unit, while refusing silently replaces the user's tuned
  value with the new firmware default (the Kansas -> Lima load-axis
  loss from the previous entry).
- Updated UnitsExpressionMigrationTest to assert the FIXED behavior:
  the three former bug-documenting assertFalse() flipped to
  assertTrue(); added differentLiteralUnitsAreStillRefused (afr vs
  lambda) proving the literal-vs-literal guard is untouched.

Key decisions and why:
- Tolerate (skip) expression units rather than evaluate them: proper
  evaluation of bitStringValue(...) needs the ini's string lists plus
  the live selector field values - far beyond this comparison's reach.
  The check keeps guarding real literal unit changes; the remaining
  type/row/col checks in DefaultTuneMigrator and
  DefaultIniFieldMigrationStrategy still apply to expression-unit
  fields.
- Both call sites (DefaultTuneMigrator, DefaultIniFieldMigrationStrategy)
  share the helper, so scalars (boostCutPressure & friends) are covered
  by the same one-line policy.

Validation:
- ./gradlew :ecu_io:test - all 25 suites green, including the 5-test
  UnitsExpressionMigrationTest.
- ./gradlew :ui:test --tests '*Migrat*' --tests '*migration*' - all
  migration suites green, notably DefaultTuneMigratorTest (26 tests,
  includes the afr-vs-lambda refusal) and CalibrationsHelperTest (19).

Open follow-ups:
- fw-iws's end-to-end KansasLimaMigrationTest (RED repro against the
  submodule copy of this code) flips green once ext/fw-private/ext/rusefi
  picks up this change.
- Optional future hardening: same-evaluated-unit check for expressions
  once an expression evaluator with ini context is available.

## 2026-08-27 - Fix: "Grab baro value from MAP" latched 101.325 kPa (#9744)

What was done:
- Root-caused rusefi#9744: with `useFixedBaroCorrFromMap` enabled, barometric
  pressure stayed at 101.325 kPa even though MAP reported ~95 kPa at key-on.
- `initMapDecoder()` (controllers/sensors/impl/map.cpp) read
  `Sensor::get(SensorType::MapSlow).value_or(STD_ATMOSPHERE)`. In
  commonInitEngineController() `initNewSensors()` (engine_controller.cpp:440)
  only *subscribes* slowMapSensor to the ADC; `initSensors()` ->
  `initMapDecoder()` runs three lines later on the same thread, so no slow-ADC
  callback has fired and MapSlow is always invalid. The `.value_or()` therefore
  returned STD_ATMOSPHERE = 101.325, `validateBaroMap()` accepted it (plausible
  range is 60..110 kPa), and `Sensor::setMockValue(BarometricPressure, ...)`
  latched it permanently (`m_useMock` is sticky, sensor.cpp:19).
- Deferred the grab to the slow callback:

  | File | Change |
  |---|---|
  | controllers/sensors/impl/map.cpp | `initMapDecoder()` now only arms `baroFromMapPending` + resets a Timer; new `updateFixedBaroFromMap()` performs the grab |
  | controllers/sensors/impl/map.h | declares `updateFixedBaroFromMap()` (reaches all TUs via pch -> allsensors.h) |
  | controllers/algo/engine.cpp | calls it from `periodicSlowCallback()`, right after `updateSlowSensors()` |
  | unit_tests/tests/sensor/test_baro_from_map.cpp | new, 5 tests |
  | unit_tests/tests/tests.mk | registers the new test file |

Key decisions and why:
- One shot per valid sample: as soon as MapSlow becomes valid we validate and
  either latch or disable, and never retry. Retrying would re-run
  `validateBaroMap()` every slow callback and spam `warning()`.
- Engine-turning guard (`Rpm > 0` -> give up): MAP only reads atmosphere with
  the engine stopped, so a late first sample must not be trusted.
- 3 s timeout -> one `OBD_Barometric_Press_Circ` warning, then give up. Covers
  MAP not configured / sensor faulted, without waiting forever.
- On any failure path we leave BarometricPressure *unregistered* rather than
  mocking STD_ATMOSPHERE. That matches the pre-existing "the fixed baro
  correction will be disabled" branch: `getBaroCorrection()` returns 1 when
  `!hasSensor(BarometricPressure)` (fuel_math.cpp:457). It also makes the up-to
  50 ms delay before the first grab harmless - correction is neutral meanwhile.
- Not made an EngineModule: no TS page, and a two-line hook keeps the change
  small. The pre-existing "TODO: do literally anything other than this" on the
  setMockValue hack is left in place - out of scope here.

Validation:
- RED first (per .junie/guidelines.md "Bug Fix Process"), retrofitted: I wrote
  fix and test together, which violates the mandated order, so I proved the
  test's RED afterwards by temporarily restoring the pre-fix behaviour in
  map.cpp. 4 of 5 tests failed, with the diagnostic literally reading
  `Which is: 101.325` - the issue's symptom. Restored, all 5 pass.
- Full suite after restore: 1198 tests / 236 suites, all pass.

Environment notes (not repo changes):
- This machine had no `make`/gcc on PATH, so `unit_tests/test.sh` fails with
  `make: command not found`. Built with the MSYS2 UCRT64 toolchain by exporting
  PATH=/c/msys64/ucrt64/bin:/c/msys64/usr/bin.
- That GCC is 16.1.0 (much newer than CI) and rejects pre-existing
  `unit_tests/mocks.cpp:38` (`MockAirmass::MockAirmass() :
  AirmassVeModelBase(veTable)`) with `-Werror=maybe-uninitialized`. Worked
  around on the command line only, via `make UDEFS='-Wno-error=maybe-uninitialized'`.
  `UDEFS` is the free additive slot (rules.mk:53 `DEFS = $(DDEFS) $(UDEFS)`,
  `UDEFS =` empty at unit_test_rules.mk:235). Do NOT use `DDEFS` for this - it
  carries the real project `-D`s including `META_GENERATED_H_OVERRIDE`, and
  overriding it from the command line breaks the whole build.

Open follow-ups:
- clang build of unit tests not verified: no clang in this environment (MSYS2
  install has no clang64/ucrt64 clang). CLAUDE.md wants both compilers; left to CI.
- `unit_tests/mocks.cpp:38` will need a real fix (or a targeted suppression)
  whenever CI moves to GCC 16.
- `useFixedBaroCorrFromMap` remains boot-only (unchanged by this fix):
  `initMapDecoder()` is not re-run on Burn, so toggling it in TS still needs a
  reboot. Not listed in the ini `requiresPowerCycle` set - candidate for
  docs/hardware-reinit-and-power-cycle.md if it ever confuses someone.

## 2026-08-27 - Review round on PR #10153 (baro from MAP)

What was done:
- Addressed both inline comments from dron0gus's CHANGES_REQUESTED review on
  PR #10153 (the #9744 fix from the previous entry). No objection was raised to
  the mechanism itself - deferring the grab to the slow callback, the
  engine-turning guard and the timeout all stood.

  | Comment | Change |
  |---|---|
  | "Making validateBaroMap() return SensorResult will simplify further code." | `validateBaroMap()` returns `SensorResult` instead of float-with-NaN-sentinel |
  | "Print actual value instead of \"this\"?" | Confirmation message now carries the kPa value; the two prints collapsed to one per outcome |

Key decisions and why:
- Kept the parameter as `float` and changed only the return type. The caller
  already validated the `SensorResult` from `Sensor::get(MapSlow)` before
  calling, so taking a `SensorResult` in would just move the same check around.
  The `std::isnan()` guard inside stays - it is now the only NaN handling left.
- Dropped the pre-validation `"Get initial baro MAP pressure = %.2fkPa"` line.
  With the value printed in both outcome messages (and `validateBaroMap()`
  already warning with the value on rejection) it carried no information that
  is not printed elsewhere, and it read as a success line even when the value
  was about to be rejected.
- Both findings were in code carried over unchanged from the original
  implementation rather than written fresh for the fix - worth noting as a
  pattern: moving code into a new function is a good moment to clean up its
  idioms, not just relocate them.

Validation:
- Build on master base: 0 errors. Full suite 1201 tests / 237 suites, all pass,
  BaroFromMap 5/5.
- CI on the previous commit (4173a63ed6) was fully green: 64 checks, 0 failures,
  including `build (macos-latest)` - which closes the "clang not verified"
  follow-up from the previous entry - plus `build (ubuntu-latest)`,
  `clang-format`, and `hardware-ci` on f407-discovery and nucleo_f767.

Open follow-ups:
- `unit_tests/mocks.cpp:38` still trips GCC 16's `-Wmaybe-uninitialized`; only
  a local concern until CI moves to that compiler (see previous entry).

## 2026-10-02 - PWM input TPS (RC servo pulse as throttle position)

What was done:
- New sensor `PwmInputTps` (`firmware/controllers/sensors/pwm_input_tps.*`): reads an RC-servo
  pulse (500-2500 us) on a digital input with both-edge EXTI capture and registers it directly as
  `SensorType::Tps1`, replacing the analog TPS1 when `pwmInputTpsPin` is set. Target use: a
  helicopter where the autopilot drives the throttle servo and rusEFI taps the same signal (uaEFI
  FLEX input, connector D5 / PE11) for alpha-N fueling, so the throttle body needs no TPS.

  | File | Change |
  |---|---|
  | `controllers/sensors/pwm_input_tps.h/.cpp` | New sensor: edge handling, conversion, 100 ms timeout, EXTI init/deinit |
  | `init/sensor/init_tps.cpp` | PWM input takes precedence over SENT and analog TPS1; deinit added |
  | `integration/rusefi_config.txt` | `pwmInputTpsPin`, `pwmInputTpsMinUs`, `pwmInputTpsMaxUs` |
  | `controllers/algo/defaults/default_base_engine.cpp` | 1000 / 2000 us defaults via `applyDefaultsOrFixAfterBurn()` |
  | `tunerstudio/tunerstudio.template.ini`, `secondary_panels.ini` | "PWM input TPS" dialog in the TPS page; analog TPS1 panel hidden while it is active |
  | `unit_tests/tests/sensor/test_pwm_input_tps.cpp` | 11 tests |

Key decisions and why:
- Registered as `Tps1` directly (like `SentTps`), not as `Tps1Primary`: there is no second
  channel to make a redundant pair from.
- Min > max reverses direction instead of adding an invert flag. Equal min/max -> invalid with
  `UnexpectedCode::Configuration`.
- Pulses outside 500-2500 us invalidate the sensor (Low/High); plausible pulses outside the
  calibrated span clamp to 0/100%.
- A falling edge with no preceding rising edge is ignored (signal already high at start-up, or a
  missed edge); the pin level is read in the EXTI callback, so a lost edge cannot invert the
  measurement.
- The pulse width is NOT exposed via `getRaw()`/`hasRaw()`: those are consumed as volts by the
  check engine light range checks and by the TPS "grab closed/open" buttons. Exposed as
  `getPulseWidthUs()` and printed by `sensorinfo`.
- No new output channel: TPS1 % is already logged; calibration uses `sensorinfo`.

Validation:
- Unit tests: 1358 tests / 263 suites pass (GCC 13), including the 11 new `PwmInputTps` tests
  (conversion, reversed range, implausible pulses, zero span, defaults, Tps1 replacement,
  50 and 333 Hz frames, stray falling edge, recovery, timeout).
- Not built for any firmware target (no ARM toolchain in the environment); the EFI_PROD_CODE part
  is the EXTI enable/disable, modelled on `init_flex.cpp`. Not hardware tested.

Open follow-ups:
- Bench test on uaEFI: confirm the FLEX input front end (10 k pull-up) switches cleanly on a
  3.3 V autopilot PWM signal, and check pulse-width accuracy with a scope.
- A TunerStudio gauge for the measured pulse width would make calibration easier than `sensorinfo`.
- clang build not run locally; macOS CI covers it.

## 2026-10-02 - Servo throttle output, passthrough mode

What was done:
- rusEFI now drives an RC-style throttle servo (`ServoThrottle` engine module,
  `firmware/controllers/actuators/servo_throttle.*`). Architecture change for the hybrid
  helicopter project: the autopilot no longer governs the engine. It sends a throttle request
  pulse (ArduPilot `H_RSC_MODE=3`, throttle curve), rusEFI owns the servo and will own the rotor
  speed governor. This first step is passthrough: command = request.

  | File | Change |
  |---|---|
  | `controllers/actuators/servo_throttle.h/.cpp` | New module: request -> command (passthrough, hold on loss, closed before first request) -> pulse width -> hardware PWM; TPS1 = command; config-error producer |
  | `controllers/algo/engine.h` | `ServoThrottle` in the module list, before `TpsAccelEnrichment` |
  | `controllers/engine_controller.cpp` | `initServoThrottleOutput()` once at boot |
  | `controllers/core/error_handling.cpp` | `checkServoThrottleConfigError()` in `refreshConfigErrorState()` |
  | `controllers/sensors/pwm_input_tps.*` | `initPwmInputTps(registerAsTps1)`: in servo mode the pulse is the request and is not TPS1; `getPwmInputTps()` accessor replaces the unit-test-only one |
  | `init/sensor/init_tps.cpp` | Servo mode registers the command as TPS1 |
  | `integration/rusefi_config.txt` | `servoThrottlePin`, `servoThrottleFrequency`, `servoThrottleClosedUs`, `servoThrottleOpenUs` |
  | `controllers/algo/defaults/default_base_engine.cpp` | 50 Hz, 1000 / 2000 us defaults |
  | `tunerstudio/*.ini` | "Servo throttle" dialog in the TPS page; pin and frame rate require power cycle |
  | `unit_tests/tests/actuators/test_servo_throttle.cpp` | 9 tests |

Key decisions and why:
- TPS1 reports rusEFI's command, not the request: once the governor exists the two differ, and
  fueling must follow what the throttle does.
- Request lost (timeout or implausible pulse) -> hold the last command. On a helicopter, closing
  the throttle on a lost signal is the unsafe choice; the coming governor will hold rotor speed.
  Before the first valid request the command is closed (0%).
- Output started once at boot: `hardware_pwm::tryInitPin()` takes a new timer channel on every
  call and never releases one, so restarting on each burn would leak channels. Pin and frame rate
  are `requiresPowerCycle`; pulse-width calibration applies live.
- Missing request input is a level-triggered config error (refreshConfigErrorState producer), not
  a critical error: the output just holds closed.
- Output calibration (closed/open us) is separate from the input calibration, so the servo travel
  can be matched to the throttle linkage independently of the autopilot's range.

Validation:
- Unit tests: 1367 tests / 264 suites pass (GCC 13), including 9 ServoThrottle and 11 PwmInputTps
  tests. New sources also compiled with clang (`-Wall -Wextra`, syntax only): no diagnostics in them.
- First full-suite run crashed (ASan SEGV): `ConfigErrorRefresh` tests call
  `refreshConfigErrorState()` without an engine configuration; the producer now returns false
  when `engineConfiguration` is null.
- Not built for firmware (no ARM toolchain), not hardware tested.

Open follow-ups:
- Bench: confirm hardware PWM on the chosen uaEFI pin (Coil 6 = B10/PB8 TIM4, or Coil 2 =
  B14/PE5 TIM9) and the pulse width on a scope.
- Next step: rotor speed governor mode in `ServoThrottle` (request = feed-forward).
- Live data channels for request / command / pulse width would help tuning.

## 2026-10-05 - Servo throttle governor (rotor speed)

What was done:
- Closed-loop engine speed governor in `ServoThrottle` (`controllers/actuators/servo_throttle.*`):
  the throttle request from the autopilot (ArduPilot `H_RSC_MODE=3`, throttle curve) is the
  feed-forward, a PID on engine RPM adds a trim. Overspeed protection closes the throttle in both
  passthrough and governor modes.

  | File | Change |
  |---|---|
  | `controllers/actuators/servo_throttle.h/.cpp` | `ServoGovernorState` (Passthrough / Following / Governing / Overspeed), `update(request, rpm, dt)`, governor step, overspeed latch, live data |
  | `integration/rusefi_config.txt` | `servoGovernorEnabled`, `servoGovernorTargetRpm`, `servoGovernorEngageWindow`, `servoGovernorMinRequest`, `servoThrottleOverspeedRpm`, `pid_s servoGovernorPid` |
  | `console/binary/output_channels.txt` | `servoThrottleRequest`, `servoThrottlePulseUs`, `servoGovernorState`, `pid_status_s servoGovernorStatus` |
  | `controllers/algo/defaults/default_base_engine.cpp` | Migration: engage window 300 rpm, minimum request 10%; fresh tunes: PID 0.01 / 0.02 / 0, trim +-20% |
  | `tunerstudio/tunerstudio.template.ini` | Governor and overspeed fields in the "Servo throttle" dialog |
  | `unit_tests/tests/actuators/test_servo_throttle.cpp` | 15 ServoGovernor tests |

Key decisions and why:
- Feed-forward + trim, not a full PID on throttle: the autopilot's throttle curve already carries
  collective anticipation; the PID only corrects what the curve gets wrong (density altitude,
  engine condition). Trim authority (`pid_s` min/max) bounds what a bad tune or bad RPM can do.
- Governor off below `servoGovernorMinRequest`: that is how idle, motor interlock off and
  autorotation (all sent as a low request by ArduPilot) reach the throttle. A zero minimum would
  let the governor fight an idle request, so 0 is migrated to 10%.
- Engages only once RPM is inside the window below target (spool-up follows the request, like
  ArduPilot's own governor), bumpless (trim starts at 0). Leaving `Governing` resets the PID.
- Underspeed never disengages the governor: dropping the trim when the engine cannot keep up would
  remove power exactly when it is needed. The integrator is clamped to the trim authority
  (`iTermMin/Max`), so it recovers immediately when the load goes away.
- A lost request keeps governing on the last feed-forward (holds rotor speed).
- Target 0 never governs (it would trim the throttle towards 0 RPM).
- Overspeed latches until RPM is back at the governor target (or one engage window below the limit
  without the governor) to avoid chatter; 0 disables it.
- Target is engine RPM (rotor speed x gear ratio): the governor only sees engine speed, and there is
  no ratio parameter to get wrong.

Validation:
- Unit tests: 1382 tests / 265 suites pass (GCC 13), including 15 new ServoGovernor tests (spool-up,
  engage window, bumpless engage, integration to the authority limit, overspeed trim, clamping, low
  request, no RPM, zero target, lost request, overspeed latch in both modes, fast-callback path
  with mocked RPM and live data).
- Mutation check: removing the integrator clamp makes the anti-windup test fail.
- Changed sources compiled with clang (`-Wall -Wextra`, syntax only): no diagnostics in them.
- Not built for firmware (no ARM toolchain), not hardware tested.

Open follow-ups:
- Ground-run tuning on the DLE-60: start in passthrough, log `servoThrottleRequest` / TPS1 /
  RPM, then enable the governor with low gains.
- Optional fast trim through ignition timing (servo slew limits how fast throttle can correct).
- RPM source: the governor uses crank RPM, so a clutch slip shows up as rotor underspeed only via
  the autopilot's own RPM input.

## 2026-10-05 - Servo position model for TPS1 (KST SV12-12 as reference servo)

What was done:
- The project picked the KST SV12-12 (12 V rated, 8.4-13.0 V) as reference throttle servo, so no
  buck converter is needed. Its datasheet figures (vendor listings; the KST datasheet host is not
  reachable from this environment): 0.11 s/60 deg at 12 V, 8.0 kgf.cm at 12 V, 333 Hz frame rate,
  1000/1500/2000 us = -50/0/+50 deg, 800-2200 us = +-70 deg full travel.
- New optional servo position model: with `servoThrottleFullTravelMs` set, TPS1 follows the command
  at the servo's speed instead of jumping to it. At 0.11 s/60 deg a 100 deg stroke takes ~183 ms, so
  without the model alpha-N acceleration enrichment fires before the throttle has moved.

  | File | Change |
  |---|---|
  | `controllers/actuators/servo_throttle.h/.cpp` | `m_positionPercent` rate-limited towards the command; TPS1 reports it; output pulse stays the command |
  | `integration/rusefi_config.txt` | `servoThrottleFullTravelMs` (0 = off, TPS1 = command) |
  | `tunerstudio/tunerstudio.template.ini` | Field in the "Servo throttle" dialog |
  | `unit_tests/tests/actuators/test_servo_throttle.cpp` | 3 ServoPositionModel tests |

Key decisions and why:
- Model, not measurement: the servo has an internal potentiometer but no feedback wire.
- Default 0 keeps the previous behaviour; the tooltip gives the formula and the SV12-12 number.
- Frame rate default stays 50 Hz (safe for any servo); 333 Hz is recommended for the SV12-12.

Validation:
- Unit tests: 1385 tests / 266 suites pass (GCC 13), including the 3 new model tests; changed sources
  compile cleanly with clang (`-Wall -Wextra`, syntax only).

Open follow-ups:
- Reported KST factory failsafe: after ~1-1.5 s without pulses the servo moves to 1500 us (mid
  stroke). Verify on the actual servo and reprogram (KST programming card) to hold, since rusEFI
  holds the last command itself and a wiring fault should not open the throttle to mid travel.
- Measure the real stroke time on the bench (step command, video or scope on the servo pot) and
  set `servoThrottleFullTravelMs` from it.

## 2026-10-05 - DLE-60 / DLE-120 twin engine presets, Alpha-N barometric correction

What was done:
- Engine presets for the DLE-60 Twin (engine type 106) and DLE-120 Twin (107), two-stroke boxer
  twins converted to fuel injection for the hybrid helicopter project (`config/engines/dle_twin.*`).
- Opt-in barometric correction for Alpha-N (`alphaNUseBaro`): Alpha-N airmass used a hard-coded
  standard atmosphere (there was a TODO for it), so at the project's 1500-2000 m operating altitude
  every Alpha-N engine ran ~18-21% rich.

  | File | Change |
  |---|---|
  | `config/engines/dle_twin.h/.cpp` | `setDle60Twin()`, `setDle120Twin()` + shared base |
  | `controllers/algo/engine_type_e.h`, `engine_type_impl.cpp`, `config/engines/engines.mk` | `DLE_60_TWIN = 106`, `DLE_120_TWIN = 107`, board-independent |
  | `controllers/algo/airmass/alphan_airmass.cpp` | Pressure = `BarometricPressure` sensor when `alphaNUseBaro`, standard atmosphere otherwise or on sensor failure |
  | `integration/rusefi_config.txt`, `tunerstudio/tunerstudio.template.ini` | `alphaNUseBaro` bit, field next to "Alpha-N uses IAT" |
  | `unit_tests/tests/test_dle_twin.cpp` | 6 tests: configuration, one spark + one injection per revolution while running up, WOT injector duty |
  | `unit_tests/tests/ignition_injection/test_fuel_math.cpp` | `AirmassModes.AlphaNUseBaro` |

Key decisions and why:
- Both engines are twins (earlier project notes called the DLE-60 a single - wrong). The boxer's
  pistons reach TDC together and the stock DLE "TWIN" ignition fires both plugs at once, so the
  preset models one two-stroke cylinder of the full displacement: `cylindersCount = 1`,
  `IM_ONE_COIL` into a two-tower coil firing both plugs. Simultaneous firing still to be confirmed
  with a timing light on the real engines.
- Trigger: the stock hub magnet on a Hall sensor = `TT_NARROW_SINGLE_TOOTH`, `twoStroke`.
  `globalTriggerAngleOffset` = 28 is an assumption (typical magnet-to-TDC for these CDIs); an error
  goes straight into spark timing, and a larger offset errs towards retard.
- Alpha-N on TPS = servo command, with IAT and barometric correction. VE starting map rises to ~90%
  at WOT: at rated power these engines move about their swept air mass per revolution (DLE-60:
  7 hp x ~540 g/kWh at AFR ~12.5 = ~95%). A 70% ceiling (first draft) would have been ~25% lean at
  WOT - seizure risk on an air-cooled two-stroke. Lambda target 1.0 below 40% TPS, 0.85 at 80%+.
- RPM-only timing (stock-CDI-like): 10 deg up to 1500 rpm, 22 deg at 3000, 26 deg from 4000.
- Injectors sized by the WOT duty test: DLE-60 100 cc/min -> 75% at 8500 rpm; DLE-120 150 cc/min
  gave 87%, raised to 180 cc/min -> 76% at 8000 rpm.
- Servo throttle defaults for the KST SV12-12 reference servo (333 Hz, 180 ms stroke); overspeed
  closes the throttle 300 rpm below the hard rev limit (9000 / 8500).

Validation:
- Unit tests: 1392 tests / 267 suites pass (GCC 13); changed sources compile cleanly with clang
  (`-Wall -Wextra`, syntax only).
- Running test: starter 1500 rpm -> 3000 -> 6000 rpm on a 0.3 ms magnet pulse: RPM correct, no
  trigger errors, no out-of-order sparks, one spark and one injection per revolution. A jump from
  standstill straight to 6000 rpm makes the spark logic skip one dwell on purpose (out-of-order
  guard) - not a fault.
- Not run on an engine.

Open follow-ups:
- Measure the magnet-to-TDC angle (timing light at fixed cranking timing) and set
  `globalTriggerAngleOffset`.
- Choose real injectors and coil; set flow, dead times and dwell.
- Live barometric source on uaEFI for `alphaNUseBaro` (analog baro sensor or LPS25 on I2C; the
  start-up MAP reading does not follow altitude changes in flight).
- Tune VE with a wideband; check two-stroke premix stoichiometry against the wideband reading.

## 2026-10-05 - DLE crank trigger wheel: 36-1 vs 60-2

What was done:
- The project will fit a toothed crank wheel to both DLE engines instead of using the hub magnet.
  Both candidate wheels were run through the DLE presets in two-stroke mode
  (`unit_tests/tests/test_dle_twin.cpp`, 4 new tests: each wheel on each engine, 1000 rpm cranking
  then ramps to 3000 / 6000 / rated rpm).

Findings:
- Both decode cleanly: RPM within 0.2%, no trigger errors, no out-of-order sparks, one spark and one
  injection per revolution at every step.
- Acceleration tolerance is the same for both (probe, not kept): 1000 -> 6000 rpm in 5 revolutions
  (~90 ms) is clean; in 3 revolutions (~50 ms, ~100 000 rpm/s) both skip one dwell through the
  out-of-order guard. Instant steps of 3x speed also trip it on 36-1 - a test artifact.
- So the choice is mechanical (tooth size for the Hall sensor on a small wheel), not firmware.

Test harness notes:
- A wheel spinner must accumulate edge times exactly: rounding each half-tooth step to whole
  microseconds made 60-2 at 8500 rpm read 8618 rpm (59 -> 58 us).
- The rev limiter cuts fuel above `rpmHardLimit`, so "rated speed" checks must stay below it.

Validation:
- Unit tests: 1396 tests / 267 suites pass (GCC 13).

Open follow-ups:
- Switch the DLE presets from `TT_NARROW_SINGLE_TOOTH` to the chosen wheel once decided, and
  measure the missing-tooth-to-TDC angle on each engine.

## 2026-10-05 - DLE presets switched to a 36-1 crank wheel

What was done:
- `setDle60Twin()` / `setDle120Twin()`: trigger `TT_NARROW_SINGLE_TOOTH` -> `TT_TOOTHED_WHEEL_36_1`
  (two-stroke mode kept). `globalTriggerAngleOffset` placeholder changed 28 -> 90: the wheel is to be
  fitted so that the first tooth after the gap passes the sensor ~90 deg BTDC; must be measured with
  a timing light before the first start.
- `test_dle_twin.cpp`: single-pulse helper removed; the injector-duty tests now spin the preset's
  36-1 wheel; the wheel tests use the preset as-is for 36-1 and switch the trigger only for the 60-2
  alternative. The two single-pulse per-revolution tests were dropped (the wheel tests assert the
  same one spark and one injection per revolution at every speed step).

Sensor review (ZF GS100701, planned by the user):
- Single back-biased Hall, 5-24 V, open-collector sink output (needs a pull-up), ~1.5 mm typical
  air gap, 15/32-32 aluminium housing. Its recommended target is 2.5 mm teeth with 10 mm spaces and
  6.35 mm thickness, i.e. ~12.5 mm pitch -> a 36-1 wheel of ~143 mm diameter. A 50-70 mm wheel has a
  4.4-6.1 mm pitch (2.2-3.1 mm teeth and slots) - far below that guidance.
- Recommended instead: a differential (dual-element) gear-tooth sensor rated for small features,
  e.g. Honeywell SNDH-T (min 2.0 mm tooth and 2.0 mm slot, 0-2 mm air gap, 4.5-18 V, gear width
  > 5 mm recommended); SNG-Q has the same target figures. Differential sensors must be aligned with
  the direction of rotation.
- uaEFI wiring: open-collector Hall to C5 (HALL1, 4.7K pull-up, `MM100_IN_D1`) as
  `triggerInputPins[0]`; the board default is the MAX9924 VR2 input (C17), so the pin is set per
  installation, not by the engine preset.

Validation:
- Unit tests: 1394 tests / 267 suites pass (GCC 13; 1396 before minus the two dropped tests).
- Clang `-fsyntax-only` on the changed files: no diagnostics in them.

Open follow-ups:
- Wheel outside diameter (>= 60 mm keeps 36-1 teeth above the 2.0 mm minimum), steel rim >= 5 mm
  wide, sensor bracket; measure the trigger angle on each engine.

## 2026-10-05 - DLE trigger wheel size: 80 mm 36-1 for both engines

Decision: one 80 mm 36-1 wheel for both DLE-60 and DLE-120 (user). Only the adapter hub differs per
engine; the ring, sensor, air gap and rusEFI trigger settings are common. Spec recorded in the
`dle_twin.cpp` header comment and in hybrid_ctrl `docs/heli-hybrid-architecture.md`.

Check of the 80 mm wheel (36-1, 4 mm tooth height, 6 mm wide, 64 mm ring ID, steel):

| Item | Value | Limit / note |
|------|-------|--------------|
| Tooth pitch | 6.98 mm | |
| Tooth / gap width at OD | 3.49 mm | SNDH-T min 2.0 mm -> 1.75x margin |
| Missing-tooth gap | 10.5 mm | |
| Signal frequency | 180 Hz @ 300 rpm, 5.4 kHz @ 9000 rpm | SNDH-T 20 kHz max |
| Rim speed / hoop stress @ 9000 rpm | 37.7 m/s / 11 MPa | negligible for steel |
| Ring mass | ~62 g (+ aluminium adapter) | |
| Inertia | ~8e-5 kg m^2 | negligible vs. rotor |
| Missing-tooth imbalance | ~24 g mm -> ~21 N @ 9000 rpm | balance it |
| Balance hole (start value) | dia ~4.7 mm through, r = 29 mm, opposite the gap | trim by spin balancing |

- 60-2 at 80 mm would give 2.1 mm teeth - right at the sensor minimum, so 36-1 stays.
- The ZF GS100701 is still outside its recommended target at 80 mm (3.5 mm gaps vs 10 mm).
- Material: magnetic steel (1018 / C15 / S235, zinc or black-oxide finish); not 304 stainless.

Validation: comment-only firmware change; no rebuild needed beyond the earlier run (1394 pass).

Open follow-ups:
- Measure each engine's front stack (crankcase nose to drive hub, hub bolt pattern) for the two
  adapters, and the sensor bracket location at r = 41 mm from the shaft axis.
- Wheel runout <= 0.1 mm TIR so the ~1 mm air gap holds.

## 2026-10-05 - DLE trigger wheel tooth shape and sensor

Decisions (user): crank sensor Honeywell SNDH-T (dual differential Hall, min 2.0 mm tooth and slot);
narrow-tooth 36-1 wheel - 2.5 mm teeth, 4.5 mm gaps at the 80 mm OD, 5 mm tooth height - which also
gives the cheaper single-element candidates (ZF GS101205, Honeywell SNG-SPRC-001, OEM VW Hall crank
sensors) a better chance on the bench. Spec text updated in the `dle_twin.cpp` header comment;
the full wheel spec and sensor comparison live in hybrid_ctrl `docs/heli-hybrid-architecture.md`.

Check: the 36-1 decoder syncs on one edge, so tooth duty should not matter. Verified by temporarily
running the DLE wheel tests (`test_dle_twin.cpp`, WheelSpinner) with 36% tooth duty instead of 50%:
all 8 pass, same RPM accuracy and no trigger errors. The probe was not kept (the test file is
unchanged).

Validation: comment-only firmware change.

Open follow-ups:
- Bench the SNDH-T and GS101205 on the real wheel (scope at 0.5 / 1.0 / 1.5 mm air gap, cranking to
  9000 rpm).

## 2026-10-06 - DLE presets: rusEFI verbose CAN broadcast as the hybrid controller's engine status

Request (user): wire rusEFI's CAN status to the hybrid controller (HCU, r8d8/hybrid_ctrl), which
forwards it to ArduPilot as DroneCAN ICE status.

Decision: no new CAN frame. rusEFI's standard verbose broadcast (`can_verbose.cpp`,
`rusEFI_CAN_verbose.dbc`, 12 frames at base 0x200) already carries everything the ICE status can
use: RPM, timing, TPS1 (= the servo command in servo mode), MAP, CLT, IAT, EGT 1/2, lambda, injector
pulse, fuel used / flow, battery, warning counter, fuel/spark cut. Reusing it keeps the fork's CAN
format identical to upstream and the DBC valid. Not in the broadcast: baro, oil and fuel pressure,
spark dwell - the HCU sends those as unknown.

| File | Change |
|------|--------|
| `firmware/config/engines/dle_twin.cpp` | `setDleTwinCommon`: `canWriteEnabled`, `enableVerboseCanTx`, base `CAN_DEFAULT_BASE` (0x200), 11-bit, `canSleepPeriodMs` 50; header comment |
| `unit_tests/tests/test_dle_twin.cpp` | Preset expectations for the above; new `DleTwin.verboseCanLayoutForHybridController` |

The new test mocks sensors, sends one broadcast through `canTransmitMock` and pins the exact bytes
the HCU decodes (offsets, scales, signedness, +40 temperature offset, 11-bit IDs). The HCU's tests
(`firmware/tests/platform`, `fake_rusefi_broadcast()`) use the same values, so a layout change on
either side fails a test. uaEFI already enabled the broadcast in its board defaults; the preset
makes it board-independent.

Notes:
- Bus load on the power CAN (500 kbit/s): the broadcast adds 240 frames/s (~30 kbit/s) to the HCU's
  1 kHz VESC current commands and VESC status - ~40-55% total. rusEFI receives all of it; its CAN RX
  load on the F4 is a bench item.
- CLT on the air-cooled DLE is the cylinder head temperature sensor; the HCU reports it as such.
- `Sensor::getOrZero()` for CLT/IAT means a failed sensor reads 0 C on CAN; rusEFI's warning counter
  (reported by the HCU as a general engine error) is the signal for that.

Validation: unit tests 1395/1395 pass (GCC, clean build). Clang (`make CC=clang`): everything compiles, no
warnings in the changed files; the link fails in this container only because clang's ASan runtime
(`libclang_rt.asan*.a`) is not installed. HCU side: hybrid_ctrl `tools/check.sh` all green (16de0a9).

Open follow-ups:
- Bench: compare the HCU's `hcu ecu` with rusEFI's console; F4 CAN RX load with the VESC traffic.
- Baro in the broadcast once uaEFI has a live barometric sensor (would change the CAN format).

## 2026-10-06 - Hybrid controller HITL bench: nucleo_f429 HITL variant; servo throttle firmware build fix

Request (user): set up hardware-in-the-loop testing of the hybrid controller (HCU) with the parts on
hand - NUCLEO-H755 (HCU), NUCLEO-G474RE (plant emulator), NUCLEO-F439ZI, ArduPilot autopilot, Flipsky
75200 VESC. The F439 stands in for uaEFI (same STM32F4 family), so the real rusEFI firmware with the
DLE-60 preset is in the loop: crank decoding, servo throttle, tach, start/stop and the CAN broadcast.
Bench design and wiring: r8d8/hybrid_ctrl `docs/hitl.md`.

| File | Change |
|------|--------|
| `config/boards/nucleo_f429/meta-info-nucleo_f429_hitl.env` | New build variant `stm32f429_nucleo_hitl` (picked up by CI's matrix scan) |
| `config/boards/nucleo_f429/compile_stm32f429_nucleo_hitl.sh` | Build script for it |
| `config/boards/nucleo_f429/board.mk` | Variant: `HW_NUCLEO_F429_HITL`, default engine `DLE_60_TWIN`, own `FIRMWARE_ID`; plain build unchanged (MINIMAL_PINS) |
| `config/boards/nucleo_f429/board_configuration.cpp` | `custom_board_DefaultConfiguration` for the variant: HITL pins on the Zio header |
| `controllers/actuators/servo_throttle.cpp` | `engineConfiguration == nullptr` check only under `EFI_UNIT_TEST` |

HITL pins (Zio header, same positions as the HCU's Nucleo-144 signals): trigger PF13 (D7), PWM input
TPS PE11 (D5), servo throttle PE9 (D6, TIM1_CH1 hardware PWM), tach PE13 (D3), coil 1 PD15 (D9),
injector 1 PD14 (D10, unwired), start/stop button PF14 (D4, pull-down, the HCU drives it active high),
CAN1 TX PB9 / RX PB8 (D14/D15). None collide with the board's Ethernet, LED or VCP pins. Board
defaults are applied before the engine preset and the DLE preset sets no pins, so they survive.

Servo throttle build fix: since 7ac9aae3b12 `checkServoThrottleConfigError()` compared
`engineConfiguration` with nullptr. In firmware that name is the address of a global, so GCC 12+
rejects the comparison (`-Werror=address`) and every firmware build failed; unit tests, where it is a
pointer, compiled fine. Same idiom as `trigger_structure.cpp`: the check only exists under
`EFI_UNIT_TEST`.

Validation:
- No arm-none-eabi toolchain here (developer.arm.com blocked, rusefi/build_support not reachable).
  Compiled the HITL variant with the Zephyr SDK's GCC 14.3 behind an `arm-none-eabi-` shim: all 633
  objects compile except ChibiOS's newlib `syscalls.c` (that toolchain has picolibc, not newlib), so
  no link and no size figure. The servo throttle error showed up in that build, then passed after the
  fix. CI builds the variant with the real toolchain.
- `make -n` of the plain nucleo_f429 build: MINIMAL_PINS, FIRMWARE_ID nucleo_f429, no HITL flag.
- Unit tests 1395/1395 pass (GCC).

Open follow-ups:
- Confirm the variant (and every board) builds and links in CI with the official toolchain.
- On the bench: rusEFI syncs on the plant's 36-1 signal, servo pulse and coil output reach the plant,
  verbose CAN reaches the HCU at 500 kbit/s.

## 2026-10-06 - Servo throttle as a build option (EFI_SERVO_THROTTLE); F4 Hellen boards back under 1 MB

Problem: the first firmware CI run after the servo throttle build fix (401de58afa8) linked every
board except four 1 MB F4 Hellen boards with OpenBLT (736 KB application region):

| Board | Over by | Free at 241ea57 (last good) |
|-------|---------|-----------------------------|
| uaefi | 500 B | - |
| hellen121nissan | 1460 B | - |
| hellen-honda-k | 1720 B | - |
| uaefi121 | 4056 B | 628 B |

They were already over before; the servo throttle compile error since 7ac9aae3b12 hid it. The fork's
additions since upstream dcb730b10cc (PWM input TPS, servo throttle + governor + position model, DLE
presets, alpha-N baro, ~21 config fields) cost ~4.7 KB on uaefi121.

Decision (user, option 1): make the helicopter features a build option, on only where used, and trim
features a two-stroke helicopter does not use on uaEFI F4.

| File | Change |
|------|--------|
| `config/stm32f4ems/efifeatures.h` | `EFI_SERVO_THROTTLE` default FALSE (F7/H7 inherit); simulator and unit tests TRUE; kinetis/cypress FALSE |
| `controllers/actuators/servo_throttle.cpp`, `controllers/sensors/pwm_input_tps.cpp`, `config/engines/dle_twin.cpp` | bodies under `EFI_SERVO_THROTTLE` |
| `controllers/algo/engine.h` | `ServoThrottle` module entry gated |
| `controllers/engine_controller.cpp`, `controllers/core/error_handling.cpp`, `init/sensor/init_tps.cpp` | call sites gated |
| `controllers/algo/engine_type_impl.cpp` | DLE presets only with the feature; otherwise a clear firmwareError instead of "unexpected engine type" |
| `config/boards/hellen/uaefi/board.mk` | `EFI_SERVO_THROTTLE=TRUE` (all uaEFI variants); F4 only: `EFI_ALTERNATOR_CONTROL=FALSE`, `EFI_VVT_PID=FALSE` |
| `config/boards/nucleo_f429/board.mk` | HITL variant: `EFI_SERVO_THROTTLE=TRUE` |
| `config/boards/hellen/uaefi121/board.mk` | `EFI_ALTERNATOR_CONTROL=FALSE` (its margin was 628 B before the fork) |

The settings (pins, frequency, governor) stay in the configuration on every board, so the layout and
tunes are unchanged; without the feature they do nothing. Not a TS page owner, so no prepend.txt flag.

Sizes, non-LTO objects compiled with GCC 14.3 (no linker here): servo throttle 1457 B, PWM input TPS
831 B, DLE presets 1124 B, alternator control 1227 B, VVT control part of vvt.cpp ~500 B. uaEFI F4
text -2971 B and data -460 B against its 500 B overflow; uaefi121 -3412 B plus alternator against
4056 B (tight - CI decides); nissan and honda-k -3.4 KB against 1.5/1.7 KB.

Also checked: uaEFI F4 disables TIM1 PWM and TIM9 PWM is off on F4 by default, so the servo throttle
on uaEFI Coil 2 (PE5, TIM9 only) would fall back to software PWM. Use Coil 6 (PB8, TIM4).

Validation: unit tests 1395/1395 (feature on); uaefi (on, trimmed) and uaefi121 (off) compiled with
the GCC 14.3 shim: only the same newlib/picolibc-related objects fail as before, no new errors.
Linking and the final sizes come from CI.

Open follow-ups:
- Confirm all four boards link in CI; if uaefi121 is still over, the next candidate trim is chosen there.

## 2026-10-06 - Last 1 MB F4 overflows; Simulator clang build fixed

CI run 37475463726 (95834543ab1): uaefi, uaefi_pro, uaefi_pro_h7, super-uaefi and hellen-honda-k
link. Still over: uaefi121 by 252 B and mre_f4 by 112 B (mre_f4 had been skipped by the random
SKIP_RATE before).

The Simulator workflow had failed on every fork commit since 7ac9aae3b1 (master and 241ea57eee
pass), only in the clang job: `binary_mlg_logging.cpp` stores the constant `recordLength` byte-wise
into a `char` buffer, and the fork's extra output channels made its low byte 0x81 -> clang
`-Werror,-Wconstant-conversion`. GCC accepts it silently. Not caused by the servo code itself, just
by the record size it changed.

| File | Change |
|------|--------|
| `config/boards/hellen/uaefi121/board.mk` | also `EFI_VVT_PID=FALSE` (as on uaEFI F4; ~500 B non-LTO) |
| `config/boards/microrusefi/board.mk` | F4 only: `EFI_LOGIC_ANALYZER=FALSE` (1504 B non-LTO; common trim on 1 MB boards) |
| `console/binary_mlg_log/binary_mlg_logging.cpp` | explicit `static_cast<char>` for the record-length bytes |

Validation: mre_f4 compiled non-LTO with the GCC shim before the trim (logic_analyzer.o 1504 B
text); simulator compiled with clang 18 (`make USE_CLANG=yes`), every object builds, the link needs
clang's i386 ASan runtime, which this container lacks (CI has it). Final links come from CI.

Open follow-ups:
- A full firmware matrix run (workflow_dispatch builds every board; push runs skip some at random)
  to confirm no other 1 MB F4 board is over.

## 2026-10-06 - Full firmware matrix after the flash trims

Full `workflow_dispatch` run 37490910717 on 55bbb6a756f: 46 of 47 jobs pass, including uaefi,
uaefi121, mre_f4, hellen121nissan, hellen-honda-k and all alphax boards; Simulator (both
compilers) green again (run 37490906300).

The one failure was the HITL variant `nucleo_f429_hitl`: its meta-info copied
`OPENBLT_WIPE_FLASH_END_EXCLUSIVE` from the plain nucleo_f429, and `OpenBltWipeSrecGenerator` only
accepts an allow-list of bundle/bootloader names ("Unsupported wipe profile
nucleo_f429_hitl/stm32f429_nucleo_hitl/ARCH_STM32F4"). A bench board does not need the wipe image,
so the variable is dropped from the HITL meta-info instead of widening the Java allow-list.

Open follow-ups:
- Confirm the HITL variant builds (commit message `only:nucleo_f429_hitl`).

## 2026-10-07 - HITL bench default engine: DLE-120

Decision (user, relayed by the programme's design session): the stage 1.1 baseline engine is the
DLE-120 (3 x 1200 mm rotor, 37.24 kg take-off), so the HITL bench variant defaults to it. The DLE-60
stays selectable (engine type 106).

| File | Change |
|------|--------|
| `config/boards/nucleo_f429/board.mk` | `stm32f429_nucleo_hitl`: `DEFAULT_ENGINE_TYPE` `DLE_120_TWIN` |
| `config/boards/nucleo_f429/board_configuration.cpp` | Comment: the bench runs the DLE-120 preset |

Validation: default-engine and comment change only; the HITL pins are set in board defaults, before
the preset, and neither DLE preset sets pins, so they survive the switch.

## 2026-10-07 - Servo throttle request over CAN from the hybrid controller (HCU_ENGINE_CMD)

Decision (2026-10-07): the hybrid controller (HCU) sends rusEFI an engine command over CAN; rusEFI's
own governor holds speed and keeps the last command when the link is lost. Until now the request
(= governor feed-forward) could only come from the RC pulse on `pwmInputTpsPin`, and the governor
target and on/off only from the tune.

The frame is specified by the HCU (r8d8/hybrid_ctrl) and not changed here: HCU_ENGINE_CMD, 11-bit
ID 0x1A0 (configurable), DLC 8, every 10 ms, big-endian. Byte 0: RUN (bit 0), GOV_ON (bit 1); byte
1: COUNTER (bits 0-3), VERSION = 1 (bits 4-7); bytes 2-3 TARGET_RPM (0 = tune target); bytes 4-5 FF
in 0.01 % (0..10000); byte 7 CRC-8/SAE-J1850 over bytes 0-6.

Behaviour with `servoThrottleRequestSource` = CAN:
- A frame counts only with the configured standard ID, DLC 8, correct CRC, VERSION 1, FF <= 100 %
  and a COUNTER different from the last counted one (a stuck sender must not keep the command
  fresh); the first frame after boot counts. Reserved bits are not checked.
- Fresh while the last counted frame is under 100 ms old (`PWM_INPUT_TPS_TIMEOUT_MS`, as for the
  pulse). Not fresh: the last FF, target and GOV_ON are held and the governor keeps holding speed -
  the same hold as a lost pulse. A lost command never stops the engine. Before the first counted
  frame the throttle is closed.
- Governor target = TARGET_RPM when > 0, else `servoGovernorTargetRpm`; the governor runs only with
  `servoGovernorEnabled` AND GOV_ON. The overspeed latch releases at min(limit - window, effective
  target) while the governor is on, as before with the tune target.
- RUN = 0 in 3 consecutive counted frames -> `doScheduleStopEngine(StopRequestedReason::CanCommand)`,
  once per run-to-stop transition; a counted RUN = 1 frame re-arms it. Not re-issued every frame:
  each call restarts the `engineShutDownPeriod` window and prints to the console, so at 100 Hz it
  would flood the console and hold the window open for as long as RUN = 0. After the window the
  engine stays stopped because nothing cranks it (cranking is the HCU's job).
- The PWM source behaves exactly as before (all existing servo throttle tests unchanged).

Guard: new general bit `canUserControlStopOnly`. With it set, `ECU_CAN_BUS_USER_CONTROL` frames
execute only `TS_STOP_ENGINE` and ignore every other TS command (reboot, DFU, engine type, bench
tests, the X14 start/stop toggle). The other packet types of `processCanEcuControl` are unchanged.

DLE presets (`setDleTwinCommon()`): request source CAN, ID 0x1A0, `canReadEnabled`, the guard on,
and `servoGovernorMinRequest` = 20 %. The HCU sends a 12 % idle feed-forward (ArduPilot
H_RSC_IDLE) while disarmed or with the motor interlock off; once governing, the governor only drops
out below the minimum request, so at the default 10 % it would stay engaged at idle and pull the
engine back up to the target in a practice autorotation. 20 % matches the HCU's arming level.

Design decisions:
- Thread hand-over: the decoder runs in the CAN RX thread, `ServoThrottle` in the fast callback
  (which the trigger ISR also calls once when RPM appears). The command (FF, target, GOV_ON) and its
  timestamp are copied in and out under `chibios_rt::CriticalSectionLocker` (reentrant, legal in
  ISR and thread context, as in KnockController/MapAverager). Counter and RUN = 0 count are CAN
  thread only. The stop is scheduled from the CAN RX thread, like the existing CAN user control
  `TS_STOP_ENGINE` path.
- The listener is registered once at boot and `acceptFrame()` checks the request source and ID on
  every frame, so a burn needs no (unlocked) listener list re-registration.
- CRC: libfirmware's `crc8()` already is CRC-8/SAE-J1850 (its unit test value 0x0B for "12345678"
  matches), so `hcuEngineCmdCrc()` wraps it - no second CRC table in flash.
- `StopRequestedReason::CanCommand` is appended after Board1..3 (value 8) so the logged
  `stopEngineCode` values stay. `shutdown_controller.h` is not an enum-to-string input. The new
  `ServoThrottleRequestSource` enum is in `rusefi_enums.h`, so the build regenerates
  `auto_generated_commonenum.*` with it (generated, not committed).
- Live data: one byte, `servoThrottleCanCommand` (0 no frame yet, 1 fresh, 2 held), next to
  `servoGovernorState`.
- Config error: with the CAN source no PWM input pin is needed, but CAN read must be enabled.
- The decoder is compiled only with `EFI_SERVO_THROTTLE` and CAN support (or in unit tests). The
  guard, the config fields and the stop reason are on every board.

| File | Change |
|------|--------|
| `integration/rusefi_config.txt` | `servoThrottleRequestSource` (PWM input / CAN), `servoThrottleCanId`, bit `canUserControlStopOnly` (shares alphaNUseBaro's bit word) |
| `controllers/algo/rusefi_enums.h` | `enum class ServoThrottleRequestSource` |
| `controllers/algo/defaults/default_base_engine.cpp` | `servoThrottleCanId` 0 -> 0x1A0 |
| `controllers/actuators/servo_throttle_can.h/.cpp` (new) | HCU_ENGINE_CMD `CanListener`: validation, counter, freshness, RUN = 0 stop, `hcuEngineCmdCrc()`, `initServoThrottleCan()` |
| `controllers/actuators/servo_throttle.h/.cpp` | CAN request source; `update()` overload with the effective governor target/enable, `governorStep()`/`isOverspeed()` take them; config error per source; live data byte |
| `controllers/controllers.mk`, `controllers/engine_controller.cpp` | new source; listener registered once at boot |
| `controllers/shutdown_controller.h` | `StopRequestedReason::CanCommand` |
| `controllers/bench_test.h/.cpp` | `executeCanUserControlCommand()`: the guard, used by `processCanUserControl()` |
| `console/binary/output_channels.txt` | `servoThrottleCanCommand` |
| `tunerstudio/tunerstudio.template.ini` | servoThrottle dialog: request source, CAN ID, note; CAN Bus dialog: the guard |
| `config/engines/dle_twin.cpp` | CAN source, guard, CAN read, `servoGovernorMinRequest` 20 |
| `config/boards/nucleo_f429/board_configuration.cpp` | comments: the HITL pulse pin stays as the PWM-source fallback |
| `docs/AI/hardware-quality-control.md` | CAN user control: the guard and what it does not cover |
| `unit_tests/tests/actuators/test_servo_throttle_can.cpp` (new), `tests.mk` | CRC check value; valid frame; bad CRC, DLC, VERSION, FF > 100 %, 29-bit ID, other ID, repeated counter; configured ID and source; closed before the first frame; GOV_ON = 0 and tune governor off -> passthrough; frame target and target 0; loss -> hold and keep governing, no stop; stop after exactly 3 RUN = 0, not after 2, reset by RUN = 1, once per transition; config error |
| `unit_tests/tests/actuators/test_servo_throttle.cpp` | 50 % -> 12 % feed-forward drops a governing state to Following with minRequest 20 (and keeps governing at 10) |
| `unit_tests/tests/test_bench_test.cpp` | guard: stop executed, bench test and engine type ignored while set, bench test executed when clear |
| `unit_tests/tests/test_dle_twin.cpp` | preset expectations |

Validation: nothing was compiled or run. WSL has no JDK, so neither the configuration generator nor
the unit-test build can run here; the code and tests were written against the existing patterns
only. The CRC reference values were checked with a Python implementation (0x4B for "123456789").

Open follow-ups:
- CI: unit tests (GCC and clang) and the firmware matrix; flash size on uaEFI F4 (decoder) and on
  uaefi121 / mre_f4 (guard, config fields and ini text only).
- HITL bench: the DLE presets now take the request from CAN, so the bench needs the HCU sending
  HCU_ENGINE_CMD (with the pulse alone the throttle stays closed; set the request source to PWM input
  for the old setup). Check fresh/held in `servoThrottleCanCommand`, pull the CAN link (throttle
  holds, the governor keeps speed), 3 x RUN = 0 -> stop, RUN = 1 -> restart.
- After a CAN stop the `engineShutDownPeriod` window (3 s) cuts fuel even if RUN goes back to 1: the
  HCU must not crank within it, or decide whether RUN 0 -> 1 should cancel the stop
  (`ShutdownController::cancelStop()`).
- With the guard the HCU must stop via CAN user control as `TS_STOP_ENGINE` (subsystem 0x24); the
  X14 start/stop toggle is ignored. The guard does not cover ISO-TP TS over CAN, the CAN QC protocol,
  `ECU_REQ_CALIBRATION` or the OpenBLT jump frame.

## 2026-10-07 - DLE presets: rusEFI governor on, SITL gains, wider engage window

Decision (user, 2026-10-07, relayed by the programme's design session): rusEFI governs rotor speed;
the hybrid controller sends the target and feed-forward in HCU_ENGINE_CMD (entry above). The presets
never switched the governor on (`servoGovernorEnabled` defaulted off), so the CAN command's GOV_ON
bit had no effect.

| File | Change |
|------|--------|
| `config/engines/dle_twin.cpp` | `setDleTwinCommon`: `servoGovernorEnabled`, PID Kp 0.04 %/rpm, Ki 0.1 %/(rpm s), Kd 0, trim +-20 %, `servoGovernorEngageWindow` 600; `servoGovernorTargetRpm` 6750 (DLE-120) / 7650 (DLE-60) as the fallback when the frame's TARGET_RPM is 0 |
| `unit_tests/tests/test_dle_twin.cpp` | preset expectations for the above |

Why these numbers (clearwater SITL with a model of this governor, 45 kg full-collective lift-off at
2000 m ISA+15, 180 ms servo):
- The rusEFI defaults (Kp 0.01, Ki 0.02) let the rotor droop to 97.7 % - inside the hybrid
  controller's assist band, which starts at 97 %. Kp 0.04 / Ki 0.1 hold 99.3 % with 101.5 %
  overshoot (under the controller's 103 % braking threshold) and no limit cycle at hover. The model
  has no tach noise or rpm quantization: check on the engine before raising the gains.
- Engage window 600 rpm: in the SITL run-up the low-collective throttle curve (41 % feed-forward)
  with the generator loaded left the engine ~560 rpm under the target, so the 300 rpm window never
  engaged and the rotor sat at 92 %. The controller now also waits with generation until the rotor
  reaches 99 % (hybrid_ctrl), but even unloaded the margin was thin.
- Targets: 90 % of rated speed, the engine speed at the governed 1000 rpm rotor with the working
  6.75:1 drive (DLE-120); the DLE-60 value follows the same rule.

Validation: not compiled (no JDK in WSL, see above). Comment, preset and test-expectation changes only.

Open follow-ups:
- Tune on the engine: tach noise and the real servo stroke time set the usable gains.
- The drive ratio is a working value; the target follows it (TARGET_RPM from the controller wins).

## 2026-10-07 - Servo throttle CAN command and DLE presets: unit tests built and run

The two entries above were written without a build (no JDK in WSL then). With openjdk-11, p7zip-full,
dosfstools, mtools and zip installed, the unit tests were built and run (GCC 13, `make -j12`, WSL on
the Windows worktree):

- Build: clean, no new warnings (the 15 `-Wsign-compare` warnings are in existing code: gtest
  instantiations from older tests, trigger_chrysler/ford, test_fuel_math).
- Tests: 1435 / 1435 pass, 271 suites, including the 14 new `ServoThrottleCan.*` tests, the servo
  throttle and `PwmInputTps` tests, `BenchTest.canUserControlStopOnly` and the `DleTwin.*` presets.

Notes:
- The RAM-disk image step also needs `zip` (added to the dependency list in CLAUDE.md).
- A worktree created by Windows git has a `.git` file holding a Windows path, which git inside WSL
  cannot follow; `gen_signature.sh` then fails with "not a git repository". Building from WSL worked
  with `GIT_DIR` / `GIT_WORK_TREE` pointing at the `/mnt/c/...` paths.

Not run: the clang build (`make CC=clang`) and the firmware matrix - left to CI.

## 2026-10-08 - servoThrottleCanId default from HCU_ENGINE_CMD_DEFAULT_ID

`default_base_engine.cpp` wrote the servo throttle CAN ID default as the literal 0x1A0 while the DLE
presets and the decoder use `HCU_ENGINE_CMD_DEFAULT_ID` (servo_throttle_can.h); found by the
programme's shared-number drift check (clearwater design/shared_numbers.py). Now uses the constant
(the header's defines are unconditional, so the include is safe on every board).

Validation: unit tests 1435 / 1435 pass (GCC, incremental rebuild).

## 2026-10-13 - HITL stage B: F439 image, engine stop and DLE injector duty cut

Built the rusEFI stand-in for the hybrid controller's HITL bench (clearwater
`simulation/hitl/bench_hcu.md`, stage B) locally in WSL for the first time (CI does not build the
variant), and fixed what the bench run turned up. Two commits: coverage first (TDB), then the fixes.

| Change | Why |
|---|---|
| Stop window cuts spark as well as fuel (`limp_manager.cpp`) | the stop (CAN RUN = 0 or the start/stop button) cleared fuel only: on the bench the engine ran on at 5800 rpm with the coil firing; a two-stroke expects the ignition kill |
| CAN RUN = 0 renews the stop on every frame after the 3-frame debounce; RUN 0 -> 1 after our stop cancels it (`servo_throttle_can.cpp`) | the stop fired once, so the window ran out after `engineShutDownPeriod` (3 s) while the controller still said stop; and a new start was cut for 3 s |
| DLE presets: `maxInjectorDutyInstant` 200, `maxInjectorDutySustained` 120 (`dle_twin.cpp`) | the duty cut releases only below 20 % duty, which this engine (one injection per revolution, ~28 % at idle) never reaches while running: one trip = fuel cut for the rest of the flight; user decision |
| HITL variant: `STM32_HSE_BYPASS` (meta-info) | Nucleo-144 HSE is the ST-LINK's MCO clock, which needs bypass mode (as `nucleo_f767`) |
| HITL variant: `EFI_ETHERNET = no` (board.mk) | the board hung in `halInit` before USB and the LEDs; the image without Ethernet booted (the MAC init loops on the PHY's soft reset and the DMA reset) |
| HITL variant: `USE_OPENBLT=no` | the bench flashes over DFU (`EFI_DFU_JUMP` stays on); a no-Ethernet image with OpenBLT was built but not tried |
| HITL defaults: ignition key PF12 with pull-up; injector dead time flat at its 14 V value; MAP averaging off | no VBatt on the Nucleo: 0 V read as ignition off (fuel and spark cut) and stretched every pulse through the dead-time table; no MAP sensor (6548 warning flood) |

Diagnosis without SWD (the F439's ST-LINK path to the core is broken): flashed over the ROM DFU
bootloader; Zephyr's blinky with HSE bypass booted on the same chip, which isolated the hang to the
rusEFI image; an app-only, no-Ethernet image booted (blue LED blinking, USB CDC up, DLE_120_TWIN /
500 kbps / verbose CAN read back over TS).

Validation: unit tests 1437 / 1437 pass (GCC 13); coverage commit 29 / 29 on its own. Firmware
(Arm GNU 14.2 from `provide_gcc.sh`, 12 jobs): the HITL image builds, exit 0, 650912 B at 0x08000000,
sha256 0d8541d1...75679434, HSEON|HSEBYP in its clock init; the 11 warnings are existing
sign-compare / unused-parameter ones. Bench (image A, before these fixes): all four stage B
scenarios pass - seizure assist 42 ms, fuel cut 68 ms, landing stops (after the plant modelled the
injector), VESC loss. The build leaves untracked generated files for the variant
(`*_stm32f429_nucleo_hitl.h`, `rusefi_stm32f429_nucleo_hitl.ini`), not committed.

Open:
- The stop and duty fixes still need a bench run with the injector wired (simulation, stage B).
- rusEFI's tach output is a PWM at the computed RPM (`tachometer.cpp`), not a crank-synchronous
  pulse: the hybrid controller's seizure detection inherits rusEFI's RPM lag (48 ms on the bench
  against 28 ms with a direct tach), and an abruptly lost crank signal would leave the tach
  running. In a stop window the RPM (and so the tach) also freezes at its pre-stop value until the
  crank stops: `checkIfSpinning()` is forced false there, so the cycle update skips `setRpmValue()`
  and only `setStopSpinning()` (no trigger movement) zeroes it - 5820 rpm shown for a 3.3 s run-down
  on the bench. Zeroing it at the stop instead would let the controller release the stop (RUN = 1
  cancels the window) while the crank still turns, so it stays. Raised with the programme lead
  (hazard log); a direct crank input to the controller is the candidate fix.
- The plain `stm32f429_nucleo` variant has the same HSE / Ethernet exposure; not changed (not ours
  to test).

## 2026-10-13 - TunerStudio oversize page read no longer fatal on the ECU (clearwater HZ-29)

A page read inside the page but larger than one reply was refused with `TS_RESPONSE_OUT_OF_RANGE`
only under `EFI_SIMULATOR` (`handlePageReadCommand`, `tunerstudio.cpp`). On the ECU it reached
`sendResponse`, whose too-long packet trips `criticalError`: engine control stops for the rest of
the boot, so a tuning tool reading in large chunks could stop the engine in flight. Seen on the
hybrid controller's HITL bench with a 1700-byte read; the bench now reads in chunks of 400 B or
less. Two commits (TDB): coverage pinning the fatal error, then the guard on every build.

| Change | Why |
|---|---|
| `isBigPacket` guard in `handlePageReadCommand` outside `#if EFI_SIMULATOR` | remote input must never `criticalError` the ECU - the guard's own comment said so; a protocol error lets the client fall back to smaller chunks |
| `TunerstudioCommands.oversizeChunkReadIsFatal` -> `oversizeChunkReadIsRefused` | no fatal error, one OUT_OF_RANGE packet counted, the largest read that fits still answered OK |

Validation: unit tests 1438 / 1438 pass (GCC 13, 8 jobs); the coverage commit's
`TunerstudioCommands.*` 11 / 11 on its own. No firmware image built with the fix yet.

Follow-up on the stage B entry above: the fixed image (0f104f59467, built with `USE_OPENBLT=yes`,
sha256 2be0d30f...98b83b) passed all four stage B scenarios on the bench (seizure assist 38 ms,
fuel cut 65 - 73 ms over the night's runs against a 50 ms budget). The tach item is superseded:
the hybrid controller now reads its own crank hall on the 36-1 wheel (user decision), with
rusEFI's CAN RPM as the cross-check.

Open:
- Bench check of the fix (an oversize read refused, the engine keeps running) on a new image.
- Other TS commands may still reach `criticalError` from remote input; only the page read was
  checked here.

## 2026-10-14 - HZ-29 fix on the HITL bench

Bench check of 687aace7718 (simulation, stm32f429_nucleo_hitl built with `USE_OPENBLT=yes`, sha256
0920e6ca...c8be4de, updated from the previous image through OpenBLT; the bootloader region is
byte-identical). Engine governed at hover in stage B (6750 rpm, 112.8 sparks and injections/s):

| Check | Result |
|---|---|
| TS page 0 read, offset 0, 1700 B | refused, 7-byte packet with 0x84 (`TS_RESPONSE_OUT_OF_RANGE`) |
| next 6 s, sampled every 2 s | 6739 - 6755 rpm, no critical error (last error unchanged), sparks and injections steady, controller running |
| 1024 B read | answered OK with 1024 bytes |
| flight scenario in the same boot | pass, seizure assist 21 ms |

Note: `sendErrorCode()` ignores its message argument, so "RD chunk too large" never reaches the
image - the guard shows up only as code size (+12 B against the previous image).

Open: only the page-read path was audited; other TS commands that may reach `criticalError` from
remote input are not checked.

## 2026-10-14 - Audit: TunerStudio commands that can stop engine control (HZ-29 follow-up)

Read-only audit of every TS command handler (`tunerstudio.cpp`, `tunerstudio_io.cpp`,
`tunerstudio_commands.cpp`, `bench_test.cpp` `executeTSCommand`, the storage manager) for paths
where a tool's input reaches `criticalError` / `firmwareError`, a fault, or stalls the MCU while
the engine runs. Nothing changed; findings for a decision.

| # | Path | What happens | Who can trigger it |
|---|---|---|---|
| 1 | Burn of page 1 (second tables) or the Lua page -> `burnExtraFlashPage()`; X14 `TS_WRITE_FLASH`; console `writeconfig` | On INT_FLASH boards without MFS (all F4 by default, uaEFI included) these call `writeToFlashNow()` -> `MSG_CMD_WRITE_NOW`, which skips `storageAllowWriteID()`: the settings sector is erased with the engine running. On F4 the erase stalls the core, so engine control stops for the erase. Page 0 burns are correctly deferred until the engine stops | an ordinary TS Burn after editing Lua or the secondary tables; the console's write-flash button |
| 2 | `TS_PERF_TRACE_BEGIN` / `TS_PERF_TRACE_GET_BUFFER` without `ENABLE_PERF_TRACE` | `criticalError` - the commands are in `isKnownCommand()` on every build. F40x builds (uaEFI, uaefi121) have perf trace off; F42x (the HITL F439) has it on, so the bench cannot show it | the console's performance-trace action (`PTraceHelper`) |
| 3 | `TS_READ32_COMMAND` / `TS_CRC32_CHECK_COMMAND` | `validateOffsetCount()` adds 32-bit offset + count in `size_t`, which wraps on the MCU (not on 64-bit unit-test hosts): an offset near 2^32 passes, the read starts before the page; a CRC32 with a huge count runs off the end of RAM -> bus fault -> HardFault | a malformed / buggy client |
| 4 | `TS_CHUNK_WRITE_COMMAND` | `count` is checked against the page, never against the received payload: a short packet copies whatever follows the receive buffer (up to a page) into the live tune | a malformed / buggy client |
| 5 | IO commands with no engine-running interlock | stop engine, reboot, DFU jump, set engine type (resets the tune and force-writes flash; an unknown type is `firmwareError`), set default engine, ETB autocal, SD format, aux/relay bench outputs; via `TS_EXECUTE` also `hard_fault`, `soft_fault`, `resetconfig`, `rewriteconfig`, `writeconfig`. Only the spark, injector, solenoid and Lua-output benches check `running` | deliberate operator actions |
| 6 | `TS_GET_SCATTERED_GET_COMMAND` without `EFI_TS_SCATTER` | `criticalError`; F4/F7/H7 have scatter on, the simulator off | TS in high-speed mode |

Clean: page read (fixed in 687aace7718), output channels (streamed, bounds-checked), 16-bit CRC
check, page-0 burn (deferred), scatter entry types (#10155), text / config-error / tooth-logger /
trigger-scope replies (long packets allowed), query / version / bootloader replies, packet framing
(size against the receive buffer, CRC). `EFI_CAN_SERIAL` is TRUE on F4, so the whole protocol is
reachable over CAN through the ISO-TP wrapper where that channel is active - not verified for the
DLE presets.

Testing note: `handleCrcCommand()` is built only for `EFI_PROD_CODE || EFI_SIMULATOR`, so findings 2
and 6 need either a dispatch seam for unit tests or the simulator; finding 3 cannot be reproduced on a
64-bit host without 32-bit arithmetic in the check itself.

## 2026-10-15 - HZ-30 fixes: tool and bus actions that stop engine control

Fixes for the 2026-10-14 audit, decided by the user and the programme lead (clearwater HZ-30). Each
fix follows its coverage (TDB); every commit ran the full unit-test suite first (GCC 13, 8 jobs).

| Commit | Change |
|---|---|
| e8bd2e95397 | coverage: forced-write gate, perf-trace / scatter refusal, 32-bit range check, short chunk write, benches and presets while running (three small seams: `storageAllowForcedWriteID()`, `TunerStudio::handlePerfTraceCommand()` / `refuseUnsupportedCommand()`, exported `validateOffsetCount()` with `uint32_t` parameters) |
| 8c97190cfe1 | `storageAllowForcedWriteID()`: a forced settings write waits for the engine to stop on MCUs that stall during an erase; the storage thread leaves it pending ("deferred until the engine stops") |
| c564696a84e | `refuseUnsupportedCommand()` answers `TS_RESPONSE_UNRECOGNIZED_COMMAND` instead of `criticalError` |
| 93a54a3b0c0 | `validateOffsetCount()` compares without adding; `handleWriteChunkCommand()` takes the payload size the packet carries and refuses a larger count |
| 2ea6c745c73 | `refuseWhileEngineTurns()` (not stopped and not self-stimulated): every `pinbench()`, idle valve bench, X14 stepper preset / torque estimate / ETB and EWG autocal / ETB bench / SD format, TS IO presets, reboot, DFU; console engine_type, reboot, reboot_dfu, reboot_openblt, resetconfig, rewriteconfig, chibi_fault, soft_fault, hard_fault |
| 5db2ea4c95b | coverage: TS over CAN and the CAN QC protocol ignore `canUserControlStopOnly` (seam `canQcCommandAllowed()`) |
| 3a5db9873d4 | `canUserControlStopOnly` drops TS-over-CAN frames (`CanTsListener::decodeFrame`) and every CAN QC command; without it QC output control, ETB and set-engine-type refuse while the engine turns |

Bench (HITL F439, image D, before the fixes): a TS burn of the Lua page with the engine governed did
not stall the core - the 2 MB layout keeps the settings in bank 2, which erases next to code running
in bank 1 - but the erase failed (`FLASH_RETURN_BAD_FLASH`, -11) for both copies and the burn was lost;
the tune survived (both copies still read valid on the next boot). The HITL variant is switched to
uaEFI's 1 MB layout (settings in sectors 10 / 11, the code bank; `board.mk`, not yet committed) so the
bench reproduces the aircraft ECU's stall; images E (all fixes) and D1 (E with 8c97190cfe1 reverted)
are for that check.

Build break found by the first firmware build after these commits (image E, 2026-10-16): the
`uint32_t` parameters of `validateOffsetCount()` made its `"%d+%d>%d"` `efiPrintf` a `-Werror=format`
error on arm-none-eabi (`uint32_t` is `long unsigned int` there, `size_t` is `unsigned int`), so no board
built from e8bd2e95397 on while every unit test passed. Fixed with `%lu` and casts in the following
commit; image E (all fixes) then builds, 685400 B, which also compiles the console lambdas of
2ea6c745c73. Images for the bench, both on the 1 MB layout (21310a05217): E (all fixes, sha256
da58b87f...) and D1 (E with storage.cpp from e8bd2e95397, sha256 e604c433...).

Open:
- Bench: D1 reproduces the stall, E shows the deferral (simulation, hz30_burn.py).
- The cause of the -11 with the engine running on the 2 MB layout is not established (with the fix,
  F4 no longer erases while the engine turns).

## 2026-10-19 - HZ-30 bench results; refusal log; RPM frozen through the engine-stop window

HZ-30 bench (HITL F439 on the 1 MB layout, simulation's hz30_burn.py, 2026-10-16/17): image D1
(8c97190cfe1 reverted) stalls the core for ~1 s per settings erase on a Lua-page burn with the engine
governed - 675 - 1013 ms without spark or injection, 6750 -> ~3950 rpm. Image E (all fixes) prints
"forced write ... deferred until the engine stops" with no gap; after the run-off the write reaches
flash (a real power cycle 10 s after the stop kept the new data). A reboot with the engine running is
refused; TS_STOP_ENGINE still stops it.

Refusal log (28e62c02b0d): the bench saw a second fuel-pump bench request "not refused" - it was, but
`warning()` prints a code only once per `warningPeriod` and returns true on a swallowed repeat, so the
second C6703 was silent. `refuseWhileEngineTurns()` now also `efiPrintf`s when `warning()` swallows it.

RPM frozen through the engine-stop window (TDB; user request: rusEFI's own values must be trusted, not
backed up by the hybrid controller):

| Commit | Change |
|---|---|
| 5282b4641b7 | coverage: `StartStopTest.rpmFreezesDuringStopWindow` - 1200 rpm before the stop, the crank at 600 rpm inside the window, fuel and spark cut, RPM still 1200 |
| 1b25a50a951 | `RpmCalculator::checkIfSpinning()` no longer consults `ShutdownController::isEngineStop()`; the test becomes `rpmFollowsTheRunDownInStopWindow` (600 rpm); comments in `shutdown_controller.h` / `limp_manager.cpp` |

Root cause: 751355a04ba (2022-02) forced `checkIfSpinning()` false in the window so that
`onSlowCallback()` would call `setStopSpinning()` and zero the RPM. cb86c014cf1 (2022-09) changed
`onSlowCallback()` to look only at `engineMovedRecently()`, after which the forced false only made
`rpmShaftPositionCallback()` skip the cycle-start RPM update: the last value stayed until the crank
stopped (5820 rpm through a 3.3 s run-down on the HITL bench, 2026-10-13). The spinning state is
unchanged by the fix - a running engine stays RUNNING through the run-down (cranking hysteresis) and
goes STOPPED when the crank stops - so `isStopped()` users (start button, `refuseWhileEngineTurns()`,
the deferred settings write) behave as before; only the RPM value and `rpmRate` change.

Validation: coverage commit - StartStopTest 7 / 7 (the test needs `setCrankOperationMode()`: in
TEST_ENGINE's default cam mode the same pulses read 2400 rpm); fix - 1447 / 1447 (GCC 13, 8 jobs).
The `shutdown_controller.h` edit is comment-only and kept its timestamp for that run; CI rebuilds it.

Open:
- Bench check of the decaying RPM: image F (clean build of 1b25a50a951, 1 MB layout, OpenBLT,
  685408 B, sha256 e1509373...) is with simulation for the next bench run.
- Upstream: the regression is in rusEFI master too; worth offering upstream with its test.

## 2026-10-20 - HZ-39: a request lost in the run-up drops to idle; 1 MB F4 boards fit again

Run-up idle (clearwater HZ-39, user decision 2026-10-19): the stage 1.1 helicopter's stiff in-plane
rotor head has its lag mode crossing 3/rev at ~480 and 2/rev at ~730 rotor rpm during the run-up, and
the rotor must not dwell there. A request lost in the run-up was held at the last part throttle for as
long as the link stayed lost, which parks the engine - and the rotor behind its clutch - wherever the
run-up had got to. New `servoThrottleLostRequestIdle` (%, 0 = off; the DLE presets set 12, the HCU's
idle feed-forward): until RPM has first reached the governor engage window (target - window) since
the engine started, a lost request drops to it - never above the last request, still closed before
the first one. After that a lost request is held as before (flight). RPM 0 starts a new run-up. The
window uses the target whether or not the governor is on, so passthrough is covered; with no target
the run-up never ends (tested). The HCU applies the same rule to a lost
autopilot feed-forward, with its latch at 850 rotor rpm (hybrid_ctrl). The autopilot completes its
run-up only on measured rotor rpm >= 970, so the auto modes cannot take off before either latch; a
manual lift-off before "Runup Complete" is excluded by procedure (fcs).

| Change | Content |
|---|---|
| coverage | `ServoThrottleCan.lostCommandInRunUpHoldsThePartThrottle`: 4000 rpm, 30 % request, target 6000, command lost -> 30 % held, also 5 s later |
| fix | `servoThrottleLostRequestIdle` (config + TS servo throttle dialog), the run-up latch in `ServoThrottle::update()`, DLE presets 12 %; the test becomes `lostCommandInRunUpDropsToIdle`, plus `lostCommandAfterRunUpHolds` and five governor cases (idle off holds, never raises the throttle, the window with the governor off, a stop starts a new run-up, no target) |
| flash | `hellen121nissan`, `hellen-honda-k`: no logic analyzer; `uaefi` F4: no SENT support |
| CI | `hitl-firmware.yaml`: the HITL variant's complete OpenBLT image on every firmware push (fork only) |

1 MB F4 flash: "Firmware at GHA" on the fork had failed on every push since 2026-10-15 - first the
-Werror=format break (fixed in 4c39923840c), then hellen121nissan and hellen-honda-k over `flash0` by
284 / 500 B (1b25a50a951). uaEFI, the aircraft ECU, was at 204 B free (upstream master c80a500d03f:
4088 B). Against master the fork costs ~3.2 KB on every F4 board (TS audit, interlock, refusal log)
and ~3.9 KB on uaEFI (plus the servo throttle). Trims as in 86544563b58 / e2d2cf7a24b: no logic
analyzer on the two Hellens (as uaEFI and MRE F4); no SENT on uaEFI F4 only (the DLE has no SENT
sensor; F7 / H7 keep it; `ts_show_tps_sent` stays, it is shared by all uaEFI variants).

| Board | `flash0` free, CI at 1b25a50a951 | free with this change (local GCC 14.2) |
|---|---|---|
| uaefi | 204 B | 4940 B |
| hellen121nissan | -284 B | 1120 B |
| hellen-honda-k | -500 B | 932 B |

The HITL variant's meta-info keeps `USE_OPENBLT=no`; the bench's uaEFI-like images need
`USE_OPENBLT=yes` on the make line (as image F had), and the CI workflow passes it. Its BLxx check
caught the omission in a local trial build of image G.

Validation: coverage - servo throttle suites 40 / 40 on 1b25a50a951 plus the test; fix - 1454 / 1454
(GCC 13, 8 jobs). Firmware (local arm-none-eabi GCC 14.2, clean builds): uaefi, hellen121nissan,
hellen-honda-k and the nucleo_f429 HITL variant build; HITL image G (OpenBLT, 685760 B, sha256
0a664ec4...) is for the bench.

Open:
- Bench: image G with the HCU link cut mid-run-up - the throttle should drop to 12 % (simulation).
- CI to confirm the sizes; 932 B (hellen-honda-k) is the smallest margin.

## 2026-10-21 - HZ-41: the governor's full authority on a stale feed-forward; config layout fix; hellen154hyundai fit

HZ-41 (clearwater, user decision 2026-10-21): a held feed-forward cannot follow the collective. In
simulation's SITL the HCU command was lost just after the run-up and the autopilot then took off:
rusEFI held the run-up feed-forward (47 %) and its governor trimmed only within `servoGovernorPid`
min / max (+-20 %), 67 % against 78 % for hover, and without the HCU's assist the rotor sagged to
~480 rpm (the stiff in-plane head's 3/rev lag crossing) until the link returned. The same gap exists
when the HCU holds its feed-forward because the autopilot's is lost. Fix: while the feed-forward is
not live - the request lost, or the new HCU_ENGINE_CMD bit FF_HELD (byte 0 bit 2, reserved and
unchecked before, so compatible both ways) set - the trim may use the whole throttle range
(-feed-forward .. 100 - feed-forward, anti-windup to that range), so the governor alone holds the
target; once the feed-forward is live again the PID restarts from zero. The overspeed limit stays
the guard against a wrong RPM. The HCU sets FF_HELD whenever it sends RUN = 1 without the
autopilot's fresh command (hybrid_ctrl).

Config layout (found on the HITL bench with image G): `servoThrottleLostRequestIdle` had gone in
before `servoGovernorMinRequest`. The structure size did not change (the field took a padding
byte), so the bench's stored tune was accepted and read shifted by one byte: the run-up idle read
the old minimum request (20) and the minimum request read the padding (0), which the boot migration
made 10 - the governor stayed engaged at the 12 % idle. The minimum request is back at its stored
offset and the run-up idle takes the padding byte after it, which an older tune holds as 0 (off,
the old hold); `ServoGovernor.configLayout` checks the offsets. Consequence: on a tune stored before
the setting existed the HZ-39 run-up idle stays off until it is set to 12 (TS) or the DLE preset is
applied again. docs/calibration-compatibility.md and CLAUDE.md now say where a new field goes.

| Change | Content |
|---|---|
| coverage (layout) | `ServoGovernor.configLayout`: the run-up idle at the old minimum request's offset, the minimum request in the old padding byte |
| fix (layout) | `servoGovernorMinRequest` back after `servoGovernorEngageWindow`, `servoThrottleLostRequestIdle` in the padding after it; the test expects the stored offsets |
| coverage (HZ-41) | `ServoGovernor.lostRequestTrimsOnlyWithinTheTrimAuthority` (47 % + 20 % = 67 % at a 2000 rpm underspeed), `ServoThrottleCan.reservedBitTwoIsIgnored` |
| fix (HZ-41) | trim authority while not live, FF_HELD decoded, PID reset when live again; the tests become `lostRequestGovernsWithTheWholeThrottleRange` (100 %, no windup past the range, back to the live 78 %), `heldFeedForwardGovernsWithTheWholeThrottleRange`, plus `lostRequestCanCloseTheThrottle` and `heldBitIsDecoded` |
| flash | `hellen154hyundai`: no logic analyzer (CI at 4db830eeab9: 160 B over) |

HZ-39 bench results with image G (simulation, stage B): the feed-forward cut and the command cut pass
mid-run-up (rusEFI's request 18.0 -> 12.00 % within 0.3 s) and at hover (held); the stop was clean in
3 runs of 4; one untraced run-on during the stays-stopped check is unexplained (two instrumented
re-runs of the same sequence were clean). `servoThrottleCanId` 0 is live (Fresh again 0.38 s after
the write). The bench's settings were restored by RAM writes because of the layout bug above.

Validation: coverage - servo throttle suites 48 / 48 (HZ-41) and 49 / 49 (+ layout) on the old code;
fix - 1459 / 1459 (GCC 13, 8 jobs). Firmware (local GCC 14.2, clean builds): uaefi 4820 B free (the
HZ-41 code costs ~120 B there), hellen154hyundai 1328 B; HITL image H (OpenBLT BL09, 685856 B) for
the bench.

Open:
- `mre_f4` (1 MB, OpenBLT) is 216 B over on this code and was over before it (the upstream matrix
  built it on ~20 % of pushes). User decision: not built in the fork's CI (`SKIP_RATE=100`; a
  commit message with `only:mre_f4` still builds it), no further feature trim.
- Bench: image H, then simulation's take-off re-fly with the governor at full authority (the PID
  gains were tuned for +-20 %).

## 2026-10-21 - Stage 1.0 head thermistors in the DLE-60 preset; the CHT path's CAN limits

Head temperatures (user decision 2026-10-21, clearwater design 2df1028): a 47 kOhm NTC, B 3950, on
each head of the DLE-60 twin - CHT 1 on CLT, CHT 2 on AuxTemp1. The DLE-60 preset sets both curves
(`setDle47kHeadThermistor()`: 0 / 100 / 200 C at 158017 / 3278 / 350 Ohm, provisional from the
B-equation - TunerStudio takes points up to 200 C, and Steinhart-Hart through three B-curve points
reproduces it exactly, -7 C ... 250 C). The pull-up values and the AuxTemp1 input pin stay the
board's and the harness's: uaEFI's CLT has a 4.7 kOhm pull-up on the board, its AUX inputs only a
500 kOhm pull-down, so the harness adds 4.7 kOhm to 5 V for AuxTemp1. The DLE-120 keeps the board's
default CLT curve until stage 1.1's sensor is chosen.

Limits found on the way (booked in clearwater as HZ-43):
- `ResistanceFunc` rejects a thermistor above 0.98 x 5 V: on 4.7 kOhm the 47k part reads as open
  below about -7 C (the 100k part considered first: below +7 C).
- `ThermistorFunc` rejects above `CLT_UPPER_VALIDATION_LIMIT` (250 C).
- The verbose CAN broadcast carries CLT / AuxTemp as uint8 + 40, so nothing above 215 C, and a
  failed sensor goes out as 0 C (`getOrZero`). A fork frame with 0.1 C values and an invalid code is
  proposed for the user's decision.

| Change | Content |
|---|---|
| preset | DLE-60: the 47k B3950 curve on `clt` and `auxTempSensor1` |
| test | `DleTwin.dle60Configuration` converts -7 / 25 / 150 / 240 C on both and rejects 258 C |

Validation: DleTwin 9 / 9, all unit tests 1459 / 1459 (GCC 13, 8 jobs).

Open: the bought part's R-T table for the final three points (design); the AuxTemp1 pin (harness).

## 2026-10-22 - HZ-43 hybrid controller status frame 0x20C; temperatures saturate; HZ-44 held ignition key

HZ-43 (clearwater, user decision 2026-10-22): the head temperatures (CHT 1 on CLT, CHT 2 on
AuxTemp1) reached the hybrid controller only as Sensors1's uint8 + 40. Nothing above 215 C fitted,
and above it the float to uint8 conversion was out of range - undefined behaviour that wraps on x86
and ARM, so a 230 C head went out as -26 C. A failed sensor (open, or above the thermistor's 250 C
validation limit) went out as 0 C (`getOrZero`), a cold engine.

- All verbose temperature bytes (CLT, IAT, AuxTemp 1 / 2, MCU, oil, fuel) now saturate at -40 /
  215 C (`packTemperature()`). The layout is unchanged; a failed sensor still reads 0 C there.
- Fork-only frame at base + 12 (0x20C), `HybridStatus`, sent with the verbose broadcast while
  `servoThrottleRequestSource` is CAN (so only the hybrid controller's ECU sends it). Bytes 0-1 / 2-3:
  CLT and AuxTemp1, int16 0.1 C, INT16_MIN for a failed or unconfigured sensor. Byte 4: bits 0-1 the
  HCU_ENGINE_CMD state (none / fresh / held), bit 2 FF_HELD in the fresh command, bit 3 feed-forward
  live, bit 4 run-up done, bit 5 ignition on, bits 6-7 the servo throttle's overspeed entries since
  boot modulo 4 (`ServoThrottle::getOverspeedEntries()`, kept by `reset()`, so the hybrid controller
  counts by difference and an overspeed shorter than the 50 ms period still counts). Byte 5: the
  servo governor state (3 = overspeed). Bytes 6 / 7: the fuel and spark `ClearReason`. In
  rusEFI_CAN_verbose.dbc as BASE12.

HZ-44 (clearwater, user decision 2026-10-22): rusEFI cuts fuel and spark (`ClearReason::IgnitionOff`)
once `isIgnVoltage()` has been false for 0.2 s. Without a key input that is the battery input above a
hard-coded 6.0 V, read at the 20 Hz slow callback, and the 0.2 s counts from the last callback that
saw voltage - so a dip of 0.15 - 0.25 s cuts. A failed battery-voltage reading counts as 0 V and cuts
the same way. A digital key input decides alone. The DLE preset now sets it on uaEFI (`HW_HELLEN_UAEFI`)
to the FLEX input (D5, `MM100_IN_VSS`), which has a 10k pull-up on the board and stays unwired, with
`PI_PULLUP`: it always reads "on", and only the hardware's own supply limits remain. The engine stop
does not use the ignition state (CAN RUN = 0; the start/stop input, which rusEFI ignores without
ignition, then always works). The HITL Nucleo already held its own key input (F12), so the bench
cannot show the 6 V cut. The pin path of `isIgnVoltage()` is production-only, so the unit tests
cannot see the uaEFI branch: a uaEFI on the bench must show ignition on with D5 open.

| Change | Content |
|---|---|
| coverage (HZ-43) | `DleTwin.verboseCanHeadTemperatures`: 215 C at the top of the byte, 230 C neither the temperature nor the top, a failed sensor 0 C, no other frame (12) |
| fix (HZ-43) | `packTemperature()` saturation; `HybridStatus` at base + 12; DBC BASE12; the test expects 255 at 230 C, 0 below -40 C, 0x20C 2150 / 1800 / 2300 / -501 and INT16_MIN for failed; `DleTwin.hybridStatusFrame` (incl. five overspeeds -> 1 modulo 4), `DleTwin.hybridStatusFrameOnlyWithTheCanRequest`; `ServoThrottle::getOverspeedEntries()`; the layout test now sees 13 frames |
| HZ-44 | DLE preset: `ignitionKeyDigitalPin` = FLEX (`MM100_IN_VSS`), `PI_PULLUP`, on uaEFI; `DleTwin.ignitionFollowsBatteryVoltageWithoutAKeyInput` pins the cut it removes (on above 6.0 V; off 0.2 s after the last callback above 6 V; on again at the first callback above it; a failed reading counts as 0 V) |

Validation: coverage - DleTwin 10 / 10 on the old code; fix and HZ-44 - all unit tests
1463 / 1463 (GCC 13, 8 jobs). Firmware (local GCC 14.2, clean builds): uaefi 4364 B free (the frame,
the saturation and the key input cost ~460 B there), hellen121nissan 1128 B, hellen-honda-k 892 B,
hellen154hyundai 1312 B; the nucleo_f429 HITL variant builds. The uaEFI branch of the preset needs
`hellen_meta.h` for the MM100 pin names (the first uaEFI build failed without it).

Open:
- Bench on a uaEFI: ignition on with D5 open; the HZ-44 supply dip test (7 / 6.5 / 6 / 5.5 V for
  0.1 / 0.15 / 0.2 / 0.3 / 1 s) then measures the board's own limit.
- The hybrid controller decodes 0x20C (hybrid_ctrl), forwards CHT with NaN for failed, and the rest
  in an HCU status message (ID from clearwater design).

## 2026-10-26 - DLE presets: servo governor engage window 600 -> 1000 rpm

Clearwater stage 1.0 run-up (simulation 2026-10-23, SITL): on the derated DLE-60 (78 %, 1500 m
ISA+15, the hybrid controller's target 7489 rpm) with an 8 m/s crosswind, the autopilot's throttle
curve gives 51 % at the landing collective and settles the engine at 6881 rpm - 8 rpm under the
600 rpm engage window. The governor never engaged, the rotor hung at 92 % and the autopilot's 97 %
run-up gate never opened. The user chose both fixes (2026-10-24): a higher low end on the throttle
curve (simulation's parameter set) and a 1000 rpm window here (clearwater shared number
`gov_window_rpm`, design 4a8b816).

The window only sets where the governor first engages: once governing, `governorStep()` stays
engaged until the request drops below `servoGovernorMinRequest` or RPM is lost, however far the
engine droops. At 1000 rpm the run-up end of `servoThrottleLostRequestIdle` (HZ-39) moves to rotor
~852 rpm on stage 1.1 (5750 engine rpm at 6.75:1) and ~850 on stage 1.0 (6496 at 7.642:1), where
the hybrid controller also ends its run-up (`Arm_Rotor_Rpm` 850). With Kp 0.04 %/rpm the trim is at
its +20 % limit on engaging at either window; simulation re-checks the engagement overshoot and the
crosswind run-up.

| Change | Content |
|---|---|
| coverage | `DleTwin.governorEngagesFromTheOpenLoopRunUp`: 51 % feed-forward at 6881 rpm against 7489 - still following (the 600 window) |
| fix | `servoGovernorEngageWindow` 1000 in both DLE presets; the test expects governing at 6881 (trim opening the throttle past 61 %) and following just outside the window (6488); `dle60Configuration` expects 1000 |

Validation: coverage - DleTwin 14 / 14 on the 600 window; fix - all unit tests 1464 / 1464 (GCC 13,
8 jobs). No firmware code changed (a preset value), so no flash change. Simulation (2026-10-26, SITL, its
governor model): with 1000 and the raised throttle-curve low end every one of nine run-ups engages at rotor
850 and reaches the 97 % gate in 9.5 - 20 s; the rotor then overshoots +3.6 to +5.3 % (+3.2 % with 600).

Open: the overshoot after engagement - a setpoint ramp from the engagement speed is proposed (simulation
models it first, the user decides); the gains were swept with the 600 window and are untested on the engine.

## 2026-10-26 - Servo governor: the reference ramps from the engagement RPM

With the 1000 rpm engage window the governor engages ~1000 rpm under its target in the run-up.
The PID starts from zero (bumpless), but its P term alone (0.04 %/rpm in the DLE presets) saturates
the +20 % trim at once, and that carries the engine through the target: in clearwater simulation's
stage 1.0 runs (2026-10-26, SITL) the rotor overshot by +3.6 to +5.3 % (1032 rpm on the 91 % engine),
past ArduPilot's 104 % overspeed limiter threshold. User decision (2026-10-26): a setpoint ramp.

New `servoGovernorEngageRampRpmPerS` (rpm/s, 0 = off). On each engagement (Following -> Governing)
the governor's reference starts at the engine RPM and becomes min(target, max(reference + rate x dt,
RPM)) each step until it reaches the target; from then on it is the target (later target changes are
not ramped). The `max(.., RPM)` keeps the reference from falling behind an engine the feed-forward
alone accelerates, so a power recovery is never throttled back. The field takes the two padding
bytes after `servoThrottleCanId` (before the bit word), so every existing offset holds and a stored
tune reads 0 = off; `ServoGovernor.configLayout` checks it. The DLE presets set 500 rpm/s.
`ServoThrottle::getReference()` exposes the reference.

Simulation's sweep with this rule (powertrain.EcuGovernor, nine run-ups at 68 / 78 / 91 % engine,
calm and 8 m/s crosswinds): R 300 +0.1 to +1.5 %, R 500 +1.1 to +1.5 % with the 97 % run-up gate at
most 1.4 s later, R 1000 +2.2 to +2.8 %; a power recovery after a practice autorotation had the same
timing with every R and the rotor never under 97 %. Model limits: the engine's spool-up and the
clutch are assumed, the bail-out collective is a fixed 1 s pull, one wind seed.

| Change | Content |
|---|---|
| coverage | `ServoGovernor.engagingFarUnderTheTargetSaturatesTheTrimAtOnce`: engaged at 6500 against 7489 with the DLE gains, the trim is +20 % on the first step |
| fix | `servoGovernorEngageRampRpmPerS` (config, TS dialog), the reference in `governorStep()`; the test becomes `engagingFarUnderTheTargetRampsTheReference` (first step 6502.5, trim 0.10 %), plus `engageRampOffSaturatesTheTrimAtOnce`, `engageRampNeverFallsBelowTheEngine`, `engageRampEndsAtTheTarget`, `engageRampRestartsOnReEngagement` and the layout check; DLE presets 500 (`dle60Configuration`) |

Validation: coverage - ServoGovernor 25 / 25 on the old code; fix - all unit tests 1469 / 1469 (GCC 13,
8 jobs). Firmware (local GCC 14.2, clean build): uaefi 4188 B free (the ramp costs 176 B there).

Open: the gains and the ramp are untested on the engine; a bench run-up on the HITL rig.

## 2026-10-27 - DLE-60 preset: cranking RPM 1700, above the stage 1.0 starter

Clearwater stage 1.0's starter (design 2026-10-27, user's choice): a T-Motor AT4120 KV250 on 12S
through 12T/97T (8.083:1) with centrifugal pawls, driven by a FOC VESC in PPM current mode. It turns
the DLE-60 at ~1050 rpm under load, each compression costing ~25 %, and at most ~1560 rpm free on a
full pack (250 x 50.4 V / 8.083). `RpmCalculator::setRpmValue()` moves CRANKING -> RUNNING the first
time RPM reaches `cranking.rpm` and keeps RUNNING while the engine turns (the cranking hysteresis), so
at the preset's 1000 the starter alone put rusEFI on running fuel and timing before the engine had
fired. `cranking.rpm` is now 1700: 9 % above the starter's no-load limit (a +-5 % KV tolerance still
clears) and under the hybrid controller's 1800 rpm start confirm. Once the engine has fired and run
past 1700, an idle below it stays RUNNING. Condition (the same one the hybrid controller's start
confirm relies on): after firing, at the start throttle, the engine must pass ~1800 rpm before it
settles; the first engine run measures its speed at the 12 % start throttle, warm and cold.

| Change | Content |
|---|---|
| coverage | `DleTwin.dle60StarterSpeedStaysCranking`: at 1000 the starter's 1050 rpm puts rusEFI in RUNNING, and a compression's 800 rpm stays RUNNING |
| fix | DLE-60 `cranking.rpm` 1700; the test expects CRANKING at 1050 / 800 / 1500 / 1560, RUNNING at 1800 and still RUNNING at a 1500 idle |

Validation: unit tests 1470 / 1470 (GCC, WSL; make -j8). The coverage test passed against the old preset
first (DleTwin 15 / 15), then with the fix. No firmware build: the change is one constant in a
preset the uaEFI build already compiles.

Open: the engine's speed at the 12 % start throttle (first engine run); the DLE-120 keeps 900 until
stage 1.1's starter is known.

## 2026-10-27 - DLE-60 preset: coil 2 on the trailing output, the Grom 125 injector

Clearwater stage 1.0 (user decisions 2026-10-27): each plug gets its own passive single-fire coil on
uaEFI's optional IGBTs (ISL9V3040D3ST; Q7 / Q8 fitted and R20 / R21 removed - to check against the
delivered board's revision), and the fuel system is the Honda Grom 125 pump unit with its Keihin
injector (~80 cc/min, unverified). The engine model stays one cylinder (both pistons reach TDC
together), so coil 2 goes on rusEFI's trailing output with the trailing table at 0:
`turnSparkPinHighStartCharging()` schedules its charge from coil 1's dwell start and
`fireSparkAndPrepareNextSchedule()` its firing from coil 1's spark, both through `scheduleByAngle()`
at `trailingSparkAngle`, so at 0 both switch at the same timestamp. A cut spark never starts its
dwell (`limitedSpark`), so no trailing charge is scheduled either; with the trigger lost mid-dwell
the over-dwell protection fires coil 1 at 1.5 x the dwell through the same function, which releases
coil 2. Gaps found in the review, none reachable with this preset: that function returns before the
trailing fire when the dwell angle or dwell is NaN (only `dwellDutyModeEnabled` at 0 rpm), which
would leave coil 2 charged; kick-start cranking (off) fires `coils[0]` / `coils[1]` only;
`getTrailingSparkAngle()` gives 10 deg for a NaN load (alpha-N reports 100 % for a failed TPS).

Dwell stays at rusEFI's defaults, now set by the preset: 4 ms running, 6 ms cranking - on the coil's
listing (3 ohm, 16 mH) ~2.1 A / ~36 mJ and ~2.7 A / ~58 mJ. Injector flow 80: on the preset's
starting VE and lambda (1.3 ms dead time, the unit tests' 0 V bin) full-throttle duty is 80 % at the
governed 7500 rpm and 89 % at the rated 8500; design's estimate from the rated fuel flow is higher
(91 - 94 % at 7500 with 0.8 - 1.0 ms of dead time). A 110 - 120 cc/min injector of the same fit for
full power (HZ-28). The HITL Nucleo's coil 2 is PF15 (Zio D2; the plant's G474 PA1, TIM2 CH2,
simulation 2026-10-27); it stays idle under the bench's default DLE-120 preset.

| Change | Content |
|---|---|
| coverage | `DleTwin.dle60SecondCoil` (coil 1 once a revolution, 6 / 4 ms dwell at 1000 / 3000 / 7500 rpm, the trailing output idle), `everySparkCutCutsBothCoils` (hard rev limit, engine stop, Lua cut) and `trailingCoilReleasedWhenTheTriggerStopsInDwell` with the trailing spark at 0 set by the test, `dle60Configuration` / `dle120Configuration` trailing off, DLE-60 100 cc/min; the wheel spinner records both coil outputs event by event (`CoilEdges`) |
| fix | DLE-60: `enableTrailingSparks`, trailing table 0, `setConstantDwell(4)`, cranking dwell 6, `injector.flow` 80, on uaEFI coil 1 MM100_IGN1 (B15) and coil 2 MM100_IGN2 (B14); HITL Nucleo `trailingCoilPins[0]` PF15. Tests: coil 2 edge for edge with coil 1 at the same timestamps, the cut and trigger tests on the preset alone, `dle60InjectorDutyAtRatedPower` at 7500 (< 85 %) and 8500 (85 - 100 %) |

Validation: coverage - DleTwin 18 / 18 on the old preset; fix - all unit tests 1473 / 1473 (GCC, WSL,
8 jobs). Firmware (local GCC 14.2, clean build): uaEFI F4 4124 B free, the change costs 64 B.

Open: the IGBT positions, the coil current and the spark on the bench; the injector's flow and dead
time at 12 / 14 V; a timing light on both plugs at the first engine run.

## 2026-10-27 - 0x20C marks a failed IAT; the HCU sends it as unknown

Clearwater fcs (HITL bench, image I, no intake sensor fitted): the autopilot logged the intake
temperature as 273.25 K. Sensors1 (base + 3) sends `getOrZero(Iat)`, so an absent or failed sensor
goes out as exactly 0 C; the hybrid controller passed it on, and DroneCAN's float16 rounds 273.15 K to
273.25 K. Nothing in the frames told 0 C from no sensor - the heads' case before 0x20C (HZ-43). 0x20C
is full, so its byte 5 now holds the governor state in bits 0 - 1 (values 0 - 3, as before) and
`iatInvalid` in bit 2; a valid IAT leaves the byte as it was. hybrid_ctrl decodes the bit and sends
NaN, and from a rusEFI without it treats exactly 0 C as unknown, as for the heads. rusEFI's fueling
is unaffected: alpha-N falls back to its standard 20 C for a failed IAT.

| Change | Content |
|---|---|
| coverage | `DleTwin.verboseCanIntakeTemperature`: 23 C is byte 63; without the sensor byte 40 (0 C), 0x20C byte 5 the governor state alone |
| fix | `HybridStatus::governorState : 2`, `iatInvalid : 1`; DBC BASE12 `GovernorState` 2 bits, `IatInvalid` bit 42. The test expects 0x04 without the sensor, 0x06 with the governor governing, 0x02 with -5 C |

Validation: coverage - DleTwin and ServoThrottleCan 39 / 39 on the old code; fix - all unit tests (see
below).

## 2026-10-27 - HCU stop: one console message per stop

Clearwater simulation (HITL image I): while the hybrid controller sends RUN = 0, rusEFI printed
"Let's stop this engine!" on every command frame (100 Hz), filling its text log. Since 0f104f59467
(2026-10-13) every RUN = 0 frame after the third renews the stop window through
`doScheduleStopEngine()`, which also prints; the header still said the stop was issued once per
transition. The renewals now go to `ShutdownController::stopEngine()` directly; the stop itself still
goes through `doScheduleStopEngine()`. The standing stop is unchanged (`stopHoldsWhileRunStaysZero`).

| Change | Content |
|---|---|
| coverage | `ServoThrottleCan.stopMessageWhileRunStaysZero` (a `LoggingTestSink` counting the message): 1 at the stop, 101 after 1 s of RUN = 0, 102 after RUN = 1 and a new stop |
| fix | the renewal without the message, the header's stop paragraph; the test expects 1, then 2 |

Validation: coverage - with the IAT coverage above; fixes - all unit tests 1475 / 1475 (GCC, WSL, 8 jobs).
Firmware (local GCC 14.2, clean build): uaEFI F4 4052 B free with all three changes, the IAT bit and the
stop renewal 72 B.

Open: HITL image J (both fixes and coil 2) on the bench.

## 2026-10-28 - HITL Nucleo: the DLE-60 preset by default

The HITL bench moves to clearwater stage 1.0's engine (user decision 2026-10-28): the
stm32f429_nucleo_hitl build's `DEFAULT_ENGINE_TYPE` is now `DLE_60_TWIN` (was `DLE_120_TWIN`, the stage
1.1 baseline; it stays selectable). The default applies only to a blank or reset configuration: a
bench that already holds a DLE-120 tune keeps it across a reflash with the same signature, and
switches with `set_engine_type 106` (console or TunerStudio), which resets the configuration to the
board defaults (the HITL pins, coil 2 on PF15) plus the DLE-60 preset. With the DLE-60 the bench gets
coil 2 on the trailing output, cranking up to 1700 rpm, the 80 cc/min injector, the 9000 rpm hard
limit, overspeed at 8700 and the 7650 rpm fallback governor target (the HCU's TARGET_RPM still
governs).

| Change | Content |
|---|---|
| board | `nucleo_f429/board.mk` HITL `DEFAULT_ENGINE_TYPE` DLE_60_TWIN; the comments there and in `board_configuration.cpp` |

Validation: a build default only, no unit-test reach; HITL image K is built from this commit.

Open: the plant (clearwater simulation) and the HCU's HITL builds still assume stage 1.1's drive
(6.75, 19:1, 15-pulse hall); whether they move to stage 1.0's (7.668, 9.000, 14.927) is simulation's
and the HCU's next step.

## 2026-10-28 - Correction: the engine-type command; preset changes do not reach a configured board

The console / TunerStudio command is `set engine_type 106` (`CMD_SET` + `CMD_ENGINE_TYPE` "engine_type"),
not `set_engine_type 106` as the HITL entry above and commit 33fac9ad990 say: `set_engine_type` is no
command and does nothing (clearwater simulation, 2026-10-28).

Simulation also found that the HITL bench's stored settings still had `servoGovernorEngageWindow` 600
and `servoGovernorEngageRampRpmPerS` 0 after images I and J, whose DLE presets set 1000 / 500. A preset
runs only when the engine type is set or the configuration is reset, and a reflash with the same
layout signature keeps the stored settings, so a changed preset default never reached the board. The
same holds for the aircraft's uaEFI after a firmware update. Simulation set the bench to DLE_60_TWIN
(`simulation/hitl/rusefi_preset.py`: page 0 saved first, then the engine type, a reboot and a read
back), so it now runs 1000 / 500 and the DLE-60 preset.

Open: how a preset change reaches boards in service (each tune changed by hand, or a migration) - the
user's decision.

## 2026-10-28 - Decision: DLE preset changes reach boards in service by procedure

User decision on the open item above: by procedure, no firmware migration (clearwater `hcu/README.md`
4.7, clearwater 0a6c282).

- A commit that changes a DLE preset value names each changed field and its new value in its report
  entry (and clearwater's hcu change log names the same).
- The aircraft uaEFI keeps its own calibration (sensors, throttle servo, trims), so each named field is
  set by hand in TunerStudio with the engine stopped, burnt and read back; `set engine_type 106` would
  re-apply the whole preset and drop that calibration.
- The HITL bench re-applies the preset with simulation's `rusefi_preset.py` after each image that
  changes a preset value.

Validation: a procedure only, no code change. Images J -> K change no preset value (K only makes
DLE_60_TWIN the HITL default), so the bench, already set to DLE_60_TWIN by simulation, needs nothing.

## 2026-11-03 - Start/stop input stops a cranking engine; DLE presets set uaEFI's pins; uaEFI yields PD14 to a servo on B10

Clearwater's first EFI test (the DLE-60 on a stand, uaEFI alone, cranked by a hand drill; user decision
2026-11-03) and HZ-27. User go-ahead in the HCU session, 2026-11-03.

Start/stop: `startStopButtonToggle()` started cranking at rest and stopped the engine only when
`isRunning()`, i.e. once RPM had reached cranking.rpm since the start. Cranking, or firing slowly below
it, a press did nothing. The hybrid controller's hardwired stop is a 300 ms press of this input
(repeated every 3 s while the engine turns, clearwater `stop_pulse.c`), and the DLE-60 cranks up to
1700 rpm, so the hardwired kill could not abort a start, nor stop an engine idling below 1700 that had
never passed it. Now any press while the engine turns stops it (the `StartButton` stop window) and
releases a starter rusEFI is driving. A press at rest still starts cranking and cancels a remaining
stop window (`buttonStartCancelsStopRequest`, unchanged).

DLE presets on uaEFI (`HW_HELLEN_UAEFI`): the presets set only the HZ-44 key input and the DLE-60's two
coils, so the rest stayed the board's defaults. The trigger was C17 (VR2 through U771, MAX9924), which
clearwater's boards leave off: no RPM. No servo output meant TPS1 stayed the unwired analog D13, failed,
which alpha-N reads as full load. The TLE9201s' electronic throttle, the MAP on D9 and the pedal on
D6 / C4 stayed configured, unwired. The pins now live in `setDleTwinUaefiPins()` /
`setDle60TwinUaefiPins()`, which the presets call on uaEFI builds and the unit tests call directly.

uaEFI board: `uaefi_boardConfigOverrides()` forces `vrThreshold[0].pin` = PD14 (MM100_OUT_PWM6) on every
boot and burn. PD14 is TIM4_CH3, the timer channel of B10 (OUT_IGN6, PB8), and the STM32 hardware PWM
has no conflict check: `initVrThresholdPwm()` runs after `initServoThrottleOutput()` and restarts TIM4 at
10 kHz, and the VR curve writes the same compare register 20 times a second. A servo on B10 got a 10 kHz
signal. Setting the servo pin in TunerStudio could not avoid it (the override puts PD14 back at the next
boot, and the servo output starts only at boot). The override now leaves PD14 unassigned when
`servoThrottlePin` is B10.

Preset values changed (procedure of 2026-10-28; both DLE presets on uaEFI builds only, the HITL Nucleo
and the unit tests' presets unchanged):

| Field | New value | Was (board default) |
|---|---|---|
| `triggerInputPins[0]` | MM100_IN_D1 (C5, HALL1) | MM100_UART8_TX (C17) |
| `camInputs[0]` | none | MM100_IN_D1 (C5) |
| `camInputs[1]` | none | MM100_IN_D2 (C6) |
| `servoThrottlePin` | MM100_IGN6 (B10) | none |
| `startStopButtonPin` | MM100_IN_D4 (C9, BUTTON3) | none |
| `startStopButtonMode` | PI_DEFAULT (active high; 10k pull-down on the board) | PI_DEFAULT |
| `etbFunctions[0]`, `[1]` | DC_None, DC_None | DC_Throttle1, DC_Throttle2 |
| `map.sensor.hwChannel` | none | MM100_IN_MAP1_ANALOG (D9) |
| `throttlePedalPositionAdcChannel`, `...SecondAdcChannel` | none, none | D6, C4 |
| `auxTempSensor1.adcChannel` (DLE-60) | MM100_IN_O2S_ANALOG (D1, AUX1) | none |

For the drill test the hand throttle stays a TunerStudio setting on top: request source PWM input,
`pwmInputTpsPin` C6, governor off, cranking.rpm about 1000 (clearwater design's sheet).

| Change | Content |
|---|---|
| coverage | the uaEFI pins moved into `setDleTwinUaefiPins()` / `setDle60TwinUaefiPins()` (no behaviour change); `DleTwin.dle60UaefiPins` (uaEFI's board defaults mirrored, then the preset): the trigger on C17 and C5 a cam, no servo, start/stop or CHT 2 input, ETB / MAP / pedal configured; `StartStopTest.buttonPressWhileCranking`: at 1200 rpm with cranking.rpm 1700 a press leaves fuel, spark and the starter on |
| fix | the presets' uaEFI pins (table above); `startStopButtonToggle()` stops a turning engine and releases the starter; uaEFI's override yields PD14 to a servo on B10; the two tests expect the new values, the stop window and the starter off |

Validation: coverage - DleTwin, StartStopTest and start 29 / 29 on the old code; fix - all unit tests
1477 / 1477 (GCC, WSL, 8 jobs). Firmware (local GCC 14.2, clean build of the worktree): uaEFI F4 builds
without new warnings, flash0 749728 B, 3936 B free (4052 on 2026-10-27).

Not covered by a unit test: the uaEFI board override (board code is not in the unit-test build). Check on
the first board with the new image: after a reboot B10 carries a 333 Hz servo pulse (scope or the servo
following the hand throttle), PD14 none.

Open: the drill test's TunerStudio list shrinks to the hand throttle, governor, cranking.rpm, IAT curve
and injector flow (design's sheet); clearwater HZ-27 and hcu/README.md 2.3 can state that the hardwired
stop works at any engine speed once this is in the aircraft's image.

## 2026-11-18 - DLE presets: a cranking fuel base sized for their displacement

HITL bench (clearwater simulation, image J 6b0c672c160, DLE_60_TWIN): rusEFI injected about once in 3.6
revolutions while the plant cranked at ~1356 rpm, with a spark every revolution. Read-only TunerStudio reads on
the bench: `actualLastInjection` 44.55 ms throughout the crank, injector duty 96 - 104 %,
`crankingCycleBaseFuel` 27.0 mg in all cells, CLT failed (shown as 0.0).

Cause: the DLE presets never set the cranking fuel, so rusEFI's default base of 27 mg a cycle applied; it is
sized for cylinders of about half a litre. A failed CLT cranks as 20 C (x1.55 on the default curve): ~41.9 mg,
over 8x stoichiometric for the DLE-60's 61 cc. Image J's 80 cc/min injector (100 cc/min before) delivers
0.96 mg/ms at rusEFI's 0.72 g/cc: 43.6 ms plus ~1 ms dead time, longer than the 44.2 ms revolution at
1356 rpm. `InjectorOutputPin` stays high while pulses overlap (`overlappingCounter`), so the plant counted
fewer, longer pulses. On the engine the same tune would flood it.

Fix (user decision 2026-11-18): the presets set the base by displacement.

Preset values changed (procedure of 2026-10-28; every board, the HITL Nucleo included):

| Field | New value | Was |
|---|---|---|
| `crankingCycleBaseFuel` (all cells), DLE-60 | 5 mg | 27 mg (rusEFI default) |
| `crankingCycleBaseFuel` (all cells), DLE-120 | 10 mg | 27 mg (rusEFI default) |

At 20 C that is ~7.8 / ~15.5 mg, ~1.6x stoichiometric; the DLE-60 pulse is ~9 ms at 1356 rpm. A starting
point, to be tuned on the engine. A stored tune keeps 27 mg until the base is set by hand in TunerStudio or the
preset is re-applied (`set engine_type 106` / `107`, which resets the whole tune) - the HITL bench's included.

| Change | Content |
|---|---|
| coverage | `DleTwin.dle60CrankingFuel`, `dle120CrankingFuel` (cranking on the 36-1 wheel with the CLT failed): base 27 mg; the DLE-60 over 8x stoichiometric with a pulse longer than a revolution at 1356 rpm; the DLE-120 over 4x |
| fix | `setDle60Twin()` / `setDle120Twin()` set the base; the tests expect 5 / 10 mg, 1.2 - 2.5x stoichiometric, the pulse within a quarter of a revolution |

Validation: coverage - DleTwin 22 / 22 on the old preset; fix - DleTwin 22 / 22, all unit tests 1479 / 1479
(GCC, WSL, 8 jobs). No firmware build: preset values only.
On the HITL bench (clearwater simulation, the user's OK, 2026-11-18) the base was set to 5.0 mg by hand in
TunerStudio on image J (all 32 cells, burned at rest, read back): cranking at 1355 rpm `actualLastInjection`
9.03 ms, injector duty 20.5 % (CLT failed), the injector at 1 / rev in step with both coils, and the plant's
engine started on its own combustion; running 1798 rpm 5.23 ms, 3075 rpm 3.95 ms, 4305 rpm 3.13 ms.

Not this change: coil 2 (PF15) was silent on the same bench. The stored tune had `enableTrailingSparks` on
and `trailingCoilPins[0]` = PF15 (97), and the console's `pins` listed PF15 as "Trail 1" beside coil 1 on PD15:
the firmware side was fine. The D2 (PF15) -> plant A1 (PA1) jumper had never been fitted (clearwater
simulation/hitl/bench_hcu.md, 2026-10-28: "Jumper not fitted yet"); the user fitted it on 2026-11-18.

## 2026-11-22 - Upstream rusEFI master merged into the fork

User decision 2026-11-22: merge upstream, and the fork's no-commit rule is dropped (commit allowed,
push on the user's OK; CLAUDE.md Source Control Hygiene). Merged rusefi/rusefi master 01582c52f26
(2026-11-22) into claude/eloquent-goodall-kb9nve: 1074 upstream commits since the merge base
47fca3d51be (2026-10-02) against the fork's 78 (76 + the 2026-11-18 cranking-fuel pair, committed
first as 4f87b5f8fb1 coverage / e26c44abf41 fix).

Conflicts, 12, and how each was resolved:

| file | resolution |
|------|------------|
| `CLAUDE.md` | both new paragraphs kept. Upstream's 187e7e0f480 made `docs/report.md` a local, ignored commit-message draft; the fork keeps its tracked, append-only report (it records the DLE preset changes for the stored tunes) |
| `docs/report.md` | deleted upstream, kept |
| `hellen154hyundai/board.mk` | the fork's `EFI_LOGIC_ANALYZER=FALSE` kept (upstream only added blank lines) |
| `output_channels.txt` | the servo throttle channels after the dash bits, before upstream's new transmission fields and its RAW section; `engine` / `sdCardMode` where upstream moved them |
| `tunerstudio.cpp`, `tunerstudio_impl.h` | upstream's `handleWriteChunkFrame()` (cd271f93864, 2026-11-08: a count beyond the payload -> `TS_RESPONSE_UNDERRUN`) replaces the fork's `contentSize` argument, a fix of the same bug (HZ-29 audit). The fork's `shortChunkWriteIsRefused` is dropped: upstream's `writeChunkCountBeyondPayload` asserts the same (refused, tune untouched, a full frame written) |
| `default_base_engine.cpp` | both: the fork's servo throttle defaults and upstream's `transmissionSlipMinVss` |
| `bench_test.cpp` | both: upstream's `resetSavedBenchTestPinStates()` and the fork's `isX14ReconfiguringEngine()`; upstream added no X14 command, so the engine-turning interlock list stands |
| `can_verbose.cpp` | the fork's saturating `packTemperature()` kept |
| `init_tps.cpp` | both includes; the servo / PWM TPS branch bypasses upstream's new TPS smoothing, which filters the analog TPS |
| `test_start_stop.cpp` | both sides' tests |
| `simulator_tune.msq` | upstream's (generated) |

Follow-on fixes for upstream's changes:

| change | why |
|--------|-----|
| float literals (`0.04f`) and explicit casts in `dle_twin.cpp`, `default_base_engine.cpp`, `servo_throttle.cpp` and the DLE / servo throttle tests | upstream builds with `-Werror=float-conversion`; same values |
| `test_tunerstudio.cpp`: `handleWriteChunkCommand()` without `contentSize` | the API above |
| `ServoThrottleCan.stopMessageWhileRunStaysZero` counts the stop lines by draining `loggingSendOutputData()` | upstream's #9626 (d283b94adf4) removed `priv::LoggingTestSink` |
| `git submodule update` for ChibiOS, OpenBLT, libfirmware (moved by the merge), luaaa, wideband_firmware (stale) | a stale libfirmware fails as float-conversion errors in `scaled_channel.h` |

Configuration layout: upstream moved it. uaEFI: `engine_configuration_s` 4292 -> 4192 B,
`persistent_config_s` 16824 -> 17732 B, signature 3773879296 -> 2719445755, `FLASH_DATA_VERSION`
260908 -> 261107; 882 of 1111 `engine_configuration_s` fields have a new offset. On its first boot
with a merged image every ECU logs "Resetting due to version mismatch but preserving engine type"
(`flash_main.cpp`) and comes up on its board defaults and its engine preset (`engineType` is at
offset 0 in both layouts). Every hand-set value is gone: the HITL bench and the CW1.0 / CW1.1 tunes
have to be set again after the reflash. The DLE presets' own values (the 5 / 10 mg cranking base
included) arrive with the reset, without `set engine_type`. The fork's `ServoGovernor.configLayout`
checks only offsets inside its own block and passes.

Flash: upstream stopped embedding the TunerStudio INI image in the USB drive on F4 (59664c92a4f /
92168f76ddd, `EFI_EMBED_INI_MSD` FALSE in `stm32f4ems/efifeatures.h`), about 100 KB. TunerStudio on
an F4 board now takes the .ini from the firmware bundle, not the ECU's drive.

Validation: unit tests from clean, all 1996 / 1996 (GCC 13, WSL, 8 jobs; 1479 before the merge).
Firmware (local GCC 14.2, clean builds, application image): uaEFI F4 flash0 646676 B of 736 KB,
106988 B free (3936 B on 2026-11-03); HITL Nucleo F429 flash0 510328 B of 768 KB. Both with 10
warnings, all in upstream files (sign-compare, unused-parameter, the RWX segment). Not run: the clang
unit-test build, the simulator, the other boards (CI on the push), hardware.

Open: the reflash of the HITL bench and of the aircraft ECUs, then their tunes by hand (the user's
call; flash the complete image, `bin/compile.sh <meta-info> bin`, on OpenBLT boards); a HITL pass
with the merged image; push (the user's OK).

## 2026-12-10 - DLE-60 preset: a Bosch PST 1 MAP sensor on uaEFI's D9

Decision (the user, 2026-12-10, in clearwater HCU's session): stage 1.0 reads manifold pressure with a Bosch
PST 1 (Pressure Sensor Combined, order number 0 261 230 333, DS-S3-TF) on a hose from the manifold's port after
the butterfly (clearwater HZ-70; bench BOM rows 12.5 / 12.6). Bosch Motorsport's data: 10 - 115 kPa absolute,
0.4 - 4.65 V ratiometric on 5 V (4048 mV/bar, -4.76 mV offset), +-1.6 kPa between 10 and 85 C, 1 ms, 5 bar
maximum; Bosch Compact 4-pin, 1 ground, 2 NTC, 3 +5 V, 4 pressure. rusEFI's built-in Bosch types are 2.5 and
3 bar, so the preset sets the custom curve.

Alpha-N still sets the load. The MAP feeds the injector's pressure compensation, the logs and the verbose CAN
`map`, which the HCU forwards as DroneCAN ICE `intake_manifold_pressure_kpa` (NaN while rusEFI sends 0). A leak
after the butterfly reads as a high MAP for the throttle and rpm.

Found on the way: uaEFI's board defaults (`board_configuration.cpp`) choose `ICM_FixedRailPressure`, and the DLE
presets left the compensation to the board; rusEFI's default (the HITL Nucleo, the unit tests) is none. On uaEFI
without a MAP, "Fixed rail pressure" takes the manifold at 101.325 kPa while the barometer is live, so at full
throttle it adds fuel at altitude: +3.9 % at 2000 m (79.5 kPa), +11.8 % at 7000 m (41.1 kPa). With the MAP the
full-throttle flow is the reference flow at any altitude, and a closed throttle at sea level (MAP 30 kPa) flows
11.3 % more, so about 10 % less fuel than before. The Grom 125 unit's regulator is atmosphere-referenced
(returnless), which is what "Fixed rail pressure" models; the preset now sets it on every board.

Other MAP users checked, unchanged by a live MAP: the boost cut at 300 kPa (the PST 1 reads at most 123.6 kPa
at 5 V); DFCO is off, and a MAP only inhibits it; `complexWallModel` off; `useFixedBaroCorrFromMap` off (the
barometer is the board's U107); the check engine light's 0.2 - 4.8 V window covers 0.4 - 4.65 V; MAP averaging
stays on (rusEFI's default) with its default sampling window, for the bench to tune.

Preset values changed (procedure of 2026-10-28):

| Field | New value | Was |
|---|---|---|
| `map.sensor.hwChannel`, DLE-60 on uaEFI | D9 (`MM100_IN_MAP1_ANALOG`) | none |
| `map.sensor.type`, DLE-60 | Custom | MPX4250 (rusEFI default) |
| `mapLowValueVoltage` / `map.sensor.lowValue`, DLE-60 | 0.4 V / 10 kPa | rusEFI defaults, unused by MPX4250 |
| `mapHighValueVoltage` / `map.sensor.highValue`, DLE-60 | 4.65 V / 115 kPa | rusEFI defaults, unused by MPX4250 |
| `mapErrorDetectionTooHigh`, DLE-60 | 120 kPa | 410 kPa |
| `injectorCompensationMode`, DLE-60 | Fixed rail pressure | the board's: uaEFI Fixed rail pressure, HITL Nucleo none |

Unchanged: `mapErrorDetectionTooLow` 5 kPa (an open D9, 0 V on its pull-down, reads 0.1 kPa and fails),
`fuelReferencePressure` 300 kPa, the DLE-120 (no MAP). A stored tune keeps its MAP off until these are set by
hand in TunerStudio or the preset is re-applied (`set engine_type 106`, which resets the whole tune). On the HITL
Nucleo (no MAP pin, no barometer) the new compensation mode gives the reference flow: no fuel change. On uaEFI,
until the sensor is wired, D9 reads 0 V: expect MAP sensor-fault warnings and the check engine light, with the
compensation as with a failed MAP (the manifold at 101.325 kPa), the fuel as before.

| Change | Content |
|---|---|
| coverage | `DleTwin.dle60ManifoldPressure`: on uaEFI's pins no MAP (D9 off, MPX4250, 5 / 410 kPa), no MAP sensor registers, compensation none, the reference flow at any pressure; `dle120UaefiHasNoManifoldPressure` |
| fix | `setDle60Twin()` sets the PST 1 curve, the 120 kPa limit and "Fixed rail pressure"; `setDle60TwinUaefiPins()` puts the MAP on D9; `defaults.h` included on every board. The tests expect D9, 0.4 V = 10 kPa / 2.525 V = 62.5 kPa / 4.65 V = 115 kPa, 0 V and 5 V invalid, flow 1.0 at 2000 m full throttle, 1.1125 at sea level closed (30 kPa), 0.9629 at 2000 m with the MAP failed |

Validation: coverage - DleTwin 24 / 24 on the old preset; fix - all unit tests 1998 / 1998 (GCC, WSL, 8 jobs).
No firmware build: the HITL Nucleo variant now includes `defaults.h` in `dle_twin.cpp` unconditionally (CI
builds it on the push).

Open: the sensor's mount and hose (the user's intake CAD), its wiring on D9 / D3-D4 / D11-D12, the MAP sampling
window on the bench, the VE tune with the compensation live, and the stored tunes set by hand (the user's call).

## 2026-12-14 - Crank halls moved to aft +-15 deg: no DLE preset change

Clearwater's layout moved the crank's two Hall sensors from 30 to 15 deg either side of aft (`hall_angle` 15, the
user's decision of 2026-12-14). With the crank turning counter-clockwise from above, `hall_crank_1` (to uaEFI) meets
each tooth 15 deg of crank later and `hall_crank_2` (to the HCU) 15 deg earlier. Design asked for rusEFI's and the
HCU's trigger offsets to follow. Neither changes:

- `globalTriggerAngleOffset` (`DLE_TRIGGER_ANGLE_BTDC` 90) states where the wheel's gap sits against the sensor at
  TDC, not where the sensor sits on the airframe. The 36-1 wheel bolts to the pawl carrier, which is keyed to the
  crank, and no drawing fixes the gap's angle to the key yet. The wheel is to be clocked so that the first tooth after
  the gap passes `hall_crank_1` 90 deg BTDC; the timing light at the first cranking checks it, as the preset's header
  comment asks. Had the gap already been fixed against the key for the 30 deg position, the offset would now read 75.
- The HCU's crank input (hybrid_ctrl `tach_input.c`) measures speed from tooth intervals and finds the gap by their
  ratio: it has no angle to offset.
- The HITL plant (clearwater `simulation/hitl`) sends the HCU a copy of the crank signal it sends rusEFI, with the gap
  at the preset's 90 deg BTDC: there is no hall spacing to change.

No code, test or preset value changed. Open: the gap's clocking in the wheel's drawing, and the timing-light check of
the 90 deg at the first cranking (already in the bench procedure).

## 2026-12-26 - Servo throttle: the engine's return when the hybrid controller's command stops in electric flight

Clearwater HZ-92, user decision 2026-12-26. In electric flight the hybrid controller (HCU) flies on the assist motor
and holds the engine at idle through HCU_ENGINE_CMD. The motor's current command leaves the HCU over the same CAN bus,
so whatever stops one stops both: a dead HCU, a broken or shorted bus. rusEFI then held the 12 % idle, which is under
`servoGovernorMinRequest`, so the governor stayed off and the engine idled to the ground.

HCU_ENGINE_CMD now carries the way out beforehand, in bits that were reserved (VERSION stays 1):

- byte 0 bit 3 `REJOIN`: if this command stops, bring the engine back to TARGET_RPM without it;
- byte 6 `REJOIN_FF`: the autopilot's own feed-forward, 0.5 %/bit, above 200 read as 100 %.

With `REJOIN` in the last counted frame, a command 100 ms old opens the throttle fully until RPM is within
`servoGovernorEngageWindow` of the target; there the governor takes over on `REJOIN_FF` (never under
`servoGovernorMinRequest`), with the whole trim range and the engagement ramp, as for any lost request. Decisions:

- Full throttle only up to the window: held on, it carried the engine 2 points further through the target in
  clearwater's simulation. The form was flown there before it was written here (the power CAN lost in a 72 m hover: the
  engine drives after 1.17 s and the aircraft flies on after 23 m; without it 10.1 m/s into the ground).
- It comes before the held request and before `servoThrottleLostRequestIdle`: after a restart in flight the run-up is not
  done, and the idle would win.
- RPM 0 ends it until the next fresh frame, and the request held is then the idle again, not the full throttle: an engine
  that has died, or stands on the ground with the HCU dead, must not be started into an open throttle.
- Without a target there is no speed to stop at, so no full throttle. The overspeed limit stays above it all.
- No configuration field: the sender decides, and an HCU without the bit gets the old behaviour.

| Change | Content |
|---|---|
| coverage (7997a583e05) | `ServoThrottleCan.lostCommandInElectricFlight`: with bit 3 and byte 6 sent, the lost command leaves the throttle at 12 % for good |
| fix | `servo_throttle_can.*` decodes both; `ServoThrottle::updateRejoin()`; `HybridStatus` (0x20C) byte 5 bit 3 = REJOIN in the fresh command, bit 4 = the engine being brought back, with the DBC; the test moved to `ServoThrottleRejoin` with seven more, `DleTwin.hybridStatusFrame` extended |

Validation: coverage - the servo throttle and DLE suites on the old code, 74 / 74 with the new test. Fix - all unit
tests 2006 / 2006 (GCC 13, WSL). Firmware (local GCC 14.2, clean builds): uaEFI F4 flash0 646860 B of 736 KB (646676
on 2026-11-22), HITL Nucleo F429 510632 B of 768 KB, no new warning. Not run on hardware, nor against an HCU.

Bench: with this and an HCU that sends the bit, pulling the CAN plug or the HCU's supply in electric flight runs the
engine up to its governed speed. Stop it with RUN = 0 or the key input first.

No DLE preset value changed. Open: a step from idle to full throttle on the real engine, cold and warm (fuel transient,
the clutch's engagement), and the bus pulled on clearwater's bench.
