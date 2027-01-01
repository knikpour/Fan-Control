# Fan-Control

A small background fan controller for Gigabyte Aorus / Aero laptops, written in C++.
It is a port of [alfc](https://github.com/s-h-a-d-o-w/alfc) (MIT licensed, now archived).

It runs hidden (no window, no tray icon), reads the CPU and GPU temperatures in turn (one
every 2 seconds) and sets the two fans from curves you define in a text file.

## Supported hardware

The program talks to the laptop's embedded controller through the `GB_WMIACPI_Get` /
`GB_WMIACPI_Set` WMI classes. It works only on machines that expose those classes; see
the compatibility table in the alfc README for models known to work. On anything else
the program exits and says why in `Fan-Control.log`.

Both temperatures come from the embedded controller: its CPU sensor (`getCpuTemp`) for the
CPU fan and its first GPU sensor (`getGpuTemp1`) for the GPU fan. The second GPU sensor
(`getGpuTemp2`) is not read. The graphics driver is never queried.

## Install

1. Download `Fan-Control.7z` from the
   [releases page](https://github.com/knikpour/Fan-Control/releases) and unpack it, or build
   the **Release | x64** configuration in Visual Studio.
2. Right-click `Install.cmd` and choose **Run as administrator**.
3. Restart when asked. The first install needs a restart before Windows exposes the WMI
   classes; the installer only starts the program straight away when it can actually run.

The installer:

- copies the program to `C:\Program Files\Fan-Control`;
- keeps an existing `fan_config_split.txt` there (your curve survives upgrades);
- copies `acpimof.dll` to `C:\Windows\SysWOW64` and points the `WmiAcpi` service's
  `MofImagePath` registry value at it, remembering what was there before (the previous
  value in `HKLM\SOFTWARE\Fan-Control`, the previous DLL in
  `C:\Program Files\Fan-Control-Backup`);
- creates a scheduled task `FanControl` that starts the program at logon, elevated,
  on battery as well as AC, with no time limit.

`Uninstall.cmd` (also copied to the install folder) stops the program cleanly, removes the
task and the folder, and puts back the previous `acpimof.dll` and `MofImagePath` if there
were any. The saved copies are only discarded once everything has been put back and the
folder is gone, so an uninstall that was interrupted or partly failed can simply be run again.

## Fan curves

Edit `C:\Program Files\Fan-Control\fan_config_split.txt`. The file is read once, when the
program starts, so apply an edit with `Fan-Control.exe /restart` (or log off and on).

```
# comment
[CPU]
40:30      # at 40 C run the fan at 30 %
50:45
60:65
70:85
80:100

[GPU]
40:30
50:45
60:70
75:90
85:100
```

- One point per line: `temperature in C : fan speed in %`. Speeds between points are
  interpolated; below the first point the first speed is used, above the last the last.
- Section names are not case-sensitive. Spaces and tabs are fine. `#` and `;` start a comment.
- Up to 32 points per section. Save the file as plain text (UTF-8 or ANSI, not UTF-16).

Rules that apply whatever the file says:

- Fan speed never decreases as temperature rises (a dip in the curve is flattened).
- At 99 C and above the fans run at 100 %.
- A line that cannot be understood is ignored as a whole and reported in the log.
- A section with no usable points falls back to the built-in curve shown above.
- A file that cannot be used at all (empty, unreadable, UTF-16) gives the built-in curves.

## Battery charge limit

To stop charging at a chosen level, add this to the same file and run
`Fan-Control.exe /restart`:

```
[BATTERY]
enabled = yes
limit = 20
shutdown_limit = 80
```

| Setting | Meaning |
|---|---|
| `limit` | Stop charging at this level while the laptop is on. |
| `shutdown_limit` | Stop charging at this level while it is shut down, asleep or hibernating. Optional; without it `limit` applies there too. |
| `enabled` | `no` switches both limits off, so the battery charges normally. The numbers stay in the file for later. Optional; `yes` if left out. |

With the values above the battery charges to 20 % at most while you use the laptop, and to
80 % while it is off or asleep.

- Limits are 0 to 100. 100 means no limit (standard charging). Any other value is ignored
  and reported in the log. `enabled` also takes `on`/`off`, `true`/`false` and `1`/`0`; with
  any other value the limits stay on, and the log says so.
- Low values are sent as written, but not every laptop may honour them: the Linux driver for
  these laptops only allows 60 and above. On an AORUS 15P XD a limit of 10 did stop charging.
  A low limit also leaves little charge for use on battery.
- The laptop remembers the last limit, also while it is off (seen on an AORUS 15P XD).
  Removing the lines does not lift a limit that is already set; use `enabled = no` for that.
- Without a `limit`, `shutdown_limit` or `enabled = no` line the program does not touch the
  battery settings.
- `limit` is set at start-up, after sleep and after a WMI reconnect, then read back. If it
  cannot be confirmed it is retried for about a minute, then every 5 minutes until it works.
- `shutdown_limit` is set when Windows announces sleep, hibernation, shutdown, restart or
  sign-out. It then stays in force until the program runs again, so also at the sign-in
  screen. It is not set if the laptop loses power or is forced off, if the program is not
  running, or after `/stop`.
- The program asks Windows to close it last at shutdown, so cancelling a shutdown because of
  another open program should leave it running. If `/status` says it is not running after a
  cancelled shutdown, start it again: until then `shutdown_limit` stays in force.
- With `shutdown_limit` but no `limit`, nothing lowers the limit again when the laptop is
  back on.
- The log shows the limit that the laptop held before start-up, and the first attempt to set
  `limit`. After a shutdown the first of these should be `shutdown_limit` ("no charge limit"
  if that is 100). Later results are among the recent events in `/status`.
- "Accepted" in the log means the laptop stored the value and returned it. Whether charging
  really stops there can only be seen by watching the battery.
- The limit is not removed when the program exits. Before uninstalling, set `enabled = no`
  and run `/restart` if you want to be sure that no limit is left behind.
- A battery that is already above the limit stops charging; it is not discharged to the limit.

## Behaviour

- **Averaging.** The curve is looked up with the average of the last 3 readings of that
  sensor (each sensor is read every 4 seconds, so the three span 8 seconds). This limits what
  one hot sample can do: the fan takes a step or two and comes back, instead of heading for
  the speed that one reading would call for. A reading of 99 C or above is used as it is.
- **Ramping.** Fan speed changes are slew-limited to keep the motor's current draw smooth:
  at most +10 points per 2-second cycle going up and -5 going down, and a lower target must
  persist for 5 cycles before the fan starts to slow. At 99 C or above, and when a fan is
  heading for the 100 % fail-safe because its temperature is unknown, the limit going up is
  +25 points per cycle. The first write after start-up is the lowest speed of the curve; the
  fan ramps from there.
- **Deadband.** A target only 1 or 2 points away does not start a ramp, which avoids needless
  writes to the embedded controller. It never holds a fan short of 100 %, and a ramp that has
  started always runs to its target.
- **Hysteresis.** The fans follow a rising temperature at once but only slow down after it
  has fallen by more than 3 C, so they do not hunt around a curve step.
- **Sensor failure.** A read that fails, returns no number, or returns 0 is not trusted.
  The last good value is used for up to 5 such reads; after that:
  - CPU sensor: the CPU fan ramps to 100 % until the sensor can be read again.
  - GPU sensor: the GPU fan follows the CPU temperature instead, at the normal ramp rate
    (and goes to 100 % if the CPU sensor is gone too). Without a GPU reading the program
    cannot see a GPU that is hotter than the CPU.
- **Write failure.** A fan-speed write that fails is retried every cycle.
- **Reconnect.** After 30 seconds in which CPU reads or fan writes keep failing, a new WMI
  connection is built; the wait doubles after each attempt, up to 5 minutes. The connection
  in use is only replaced once the new one is complete. GPU read failures alone do not
  trigger a reconnect.
- **Taking control.** If switching the embedded controller to fixed mode fails (at start-up,
  after resume or after a reconnect), it is retried until it works; until then the BIOS
  keeps controlling the fans.
- **Sleep / resume.** After resume the program re-takes fan control, reads both sensors and
  sends both fans their last speeds again, then ramps from there.
- **Alternating reads.** Only one sensor is read per 2-second cycle: the CPU on one cycle,
  the GPU on the next. Both fans are still evaluated every cycle, on the latest values. This
  keeps traffic to the embedded controller at a steady 30 reads a minute at any load. A
  sensor whose last read failed is read every cycle until it works again or, for the GPU
  sensor, until the fan has fallen back to the CPU temperature.
- **Efficiency mode.** After start-up the process asks Windows to run it in efficiency mode
  (EcoQoS), where available.
- **Disk access.** The program reads the config and writes its log only while starting.
  Once it is running, its own code does not read from or write to the disk; later events are
  kept in memory and shown by `/status`.
- **Exit.** On shutdown, logoff, `/stop` or uninstall the fans are handed back to the BIOS;
  if that fails it is tried once more over a new WMI connection. If it still fails the
  program exits with code 2, `/stop` returns 2, and the install and uninstall scripts tell
  you to restart. If the process is killed (Task Manager, `taskkill /f`) it cannot hand the
  fans back at all. In both cases the fans stay at their last speed until a restart.

## Commands

Run from an elevated prompt (or accept the UAC prompt):

| Command | Effect |
|---|---|
| `Fan-Control.exe` | Start the controller (the scheduled task does this at logon). |
| `Fan-Control.exe /status` | Show current temperatures, fan percentages and recent events. |
| `Fan-Control.exe /restart` | Stop the running controller and start again, re-reading the config file. |
| `Fan-Control.exe /stop` | Stop the running controller and return the fans to BIOS control. Returns 0 on success, 1 if it is still running, 2 if it stopped but could not hand the fans back. |

## Troubleshooting

- `Fan-Control.exe /status` shows whether the controller is running, what it is doing, and its
  most recent events (sensor or write failures, resume, reconnects). These are kept in memory
  only and are lost when the program exits.
- `C:\Program Files\Fan-Control\Fan-Control.log` records each start-up: config problems (with
  line numbers), whether the hardware is supported, and the first temperatures and speeds. If
  the controller is not running, the reason is there.

## Building and testing

Open `Fan-Control.slnx` in Visual Studio and build. All configurations use the Windows
subsystem and embed a `requireAdministrator` manifest.

The control logic (config parser, curve tables, ramping, hysteresis, fail-safe) lives in
`fan_logic.h` and has no Windows dependencies. Its tests are in `tests/test_fan_logic.cpp`:

```
cl /std:c++20 /EHsc /W4 tests\test_fan_logic.cpp && test_fan_logic.exe
```

## Disclaimer

This program overrides the laptop's own fan control. The safety rules above are there to
fail towards more cooling, but you use it at your own risk.
