# Robustness log

What happens when devices are detached, unplugged and plugged back while a PC is using them.

## Method

- `tools/robustness_test.sh` on the PC, with the rig hub on the board (see [../hardware.md](../hardware.md)). It attaches both devices, opens and closes them, detaches one cleanly, then asks the person at the rig to unplug the pedals, plug them back, unplug the whole hub and plug it back. Each step is a PASS or FAIL check, and input is measured at the end.
- It records its own output (`pc.log`) and the board's serial log for the same period (`board.log`). Both carry PC clock times, so they line up.
- The raw logs of the run below are in [raw/](raw/).

## Results

One run on 2026-12-05, Wi-Fi, firmware in plain pass-through: **26 checks passed, 0 failed** (`raw/robustness-20261205-231520/`).

Read from the board's log:

- **Clean detach and re-attach: works.** The board logs `detached`, the device attaches again and transfers resume. The other device's session is not disturbed.
- **Unlink of an in-flight transfer: works.** Closing the input device on the PC shows up as `1 unlinked`, and the endpoint carries transfers again on the next open.
- **Device unplugged while attached: works.** Pulling the pedals ended only their session: `detached` and `removed` are logged in the same millisecond, with no 3 s wait for transfers. The wheelbase kept completing transfers. Plugged back, the pedals enumerated first try under a new address and attached.
- **Hub unplugged while both devices are attached: works.** Both sessions ended and both devices were removed at once (`0 device(s) present, 0 of 8 channels`). The board kept answering on port 3240 and listed nothing. Plugged back, both devices enumerated within 0.4 s, the second hub chip was turned away again, both attached and input arrived.
- **The board never restarted**: its uptime counter runs on through the whole log.
- The `USBH: Dev N EP 0 STALL` lines at every attach are the devices refusing optional requests during Linux's enumeration. They are passed on as `-EPIPE` and are normal.

## Never exercised

- A stalled bulk or interrupt endpoint. Nothing on these devices provokes one.
- Interrupt OUT (force feedback). Linux exposes none for this wheelbase; needs Windows.
- A network drop while attached (Wi-Fi loss, PC crash).

## Changelog

- 2026-12-05: First recorded run, 26 of 26 checks, including the hub unplugged while both devices were attached.
