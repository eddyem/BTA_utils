# Dome Control System over SSL-sockets

## 1. Overview

The product is a two‑part system for controlling BTA dome driven by a set of AC motors with
**ESQ‑770** frequency converters and a **Modbus I/O board** (relays, discrete inputs, ADC):

* **`dome_server`** — runs on the machine connected to the RS‑485 bus. It talks Modbus RTU to the
frequency converters and the I/O board, and serves an SSL/TLS socket (and an optional backup RS‑485
port) with a simple ASCII line protocol.
* **`dome_client`** — connects to the server (over TLS and/or backup RS‑485), keeps the dome
shared‑memory block (`bta_shdata`) up to date, drives the motors according to commands from the
higher‑level control system, and can also be used interactively in *terminal mode*.

Both binaries share the same argument parser, daemonization code, and SSL/TTY transport layer. The
client and server are mutually exclusive builds of the same sources (`-DCLIENT` / `-DSERVER`). Both
sides support a backup link over RS‑485 in case the TCP/IP connection is lost or unavailable.

Key properties:

| Property | Value |
|---|---|
| Transport | TCP + TLS (min. TLS 1.2), mutual authentication + optional backup RS‑485 |
| Default port | 4444 |
| Protocol | newline‑terminated ASCII, `key` (getter) or `key=value` (setter) |
| Motor bus | Modbus RTU over RS‑485, 10 drives, IDs 1…10 |
| Max SSL clients | 10 (`BACKLOG`) |
| Network timeout | 5 s (configurable via `-t` / `--timeout`) |


## 2. Repository layout

| File | Purpose |
|---|---|
| `main.c` | Entry point: init, parse args, start daemon |
| `cmdlnopts.c/.h` | Command line / config file parsing, hostname resolution, global `G` structure |
| `daemon.c/.h` | Daemonization, PID file, signal handling, child supervision |
| `sslsock.c/.h` | SSL context creation, non‑blocking reconnect FSM, `read_string()`, `write_string()`, backup TTY open |
| `client.c/.h` | Client main loop, terminal mode, transport failover (SSL/RS‑485), motor polling, speed control |
| `server.c/.h` | Server poll loop, non‑blocking SSL handshake, buffered replies, backup TTY handling, command dispatch |
| `motors.c/.h` | Modbus motor control, state cache, emulation, logging |
| `io.c/.h` | Modbus I/O board: relays, inputs, ADC, safety interlock logic |
| `esq770.h` | ESQ‑770 register map, command/status codes, unit conversions |
| `handlers_list.h` | X‑macro list of protocol commands (must stay sorted!) |
| `Makefile` | Build rules for `dome_client` / `dome_server` |
| `bta_shdata.c/.h` | Shared memory and command queues with the dome control subsystem |


## 3. Building

```sh
make            # release build (adds -flto); the default target
make debug      # debug build (-Werror, -DEBUG)
make clean      # remove object dirs and build.target
make xclean     # clean + remove binaries
```

Dependencies:

* [`libusefull_macros`](https://github.com/eddyem/snippets_library) (logging, CLI parsing, config files, time helpers)
  (logging, CLI parsing, config files, TTY/ringbuffer helpers, time helpers)
* OpenSSL (`libssl`, `libcrypto`)
* [`libmodbus`](https://github.com/stephane/libmodbus) (server only)
* `libcrypt` (client only)

Build details:

* The selected target is stored in `build.target`; if it contains `DEBUG`, a plain `make` also
builds the debug variant. Use `make DEF=...` to append extra defines.
* Binaries are `dome_server` and `dome_client`; objects go to `mkserver/` and `mkclient/`
respectively.
* The debug build passes `-DEBUG`, which GCC interprets as `-D EBUG`, i.e. it defines the `EBUG`
macro used throughout the code for verbose diagnostic printing and disabling daemonization.


## 4. Architecture

```
 higher-level control (GUI / SHM)                    operator (terminal mode)

            |                                                 |
       bta_shdata  <--- dome_client ---TLS (+RS-485)---> dome_server
                                                              |
                                                  Modbus RTU (RS-485)
                                                 /                    \
                                       ESQ-770 drives 1..10       I/O board
                                            (motors)          (relays/inputs/ADC)
```

* The **client** reads the shared memory block `sdat` (dome speed command, lock flags, telescope
position, server PID, etc.), polls motor state from the server in a round‑robin fashion, writes
averaged state and SEW data back into SHM, and sends status messages to the GUI via
`SendMessage()`. If the SSL connection drops or times out, it transparently fails over to the
backup RS‑485 channel while attempting non‑blocking SSL reconnection in the background.
* The **server** is a poll‑driven event loop: every iteration it advances the motor state machine,
processes the I/O board, and serves any pending SSL or backup RS‑485 traffic.
* Both sides are non‑blocking; the server uses `poll()` with a 1 ms timeout, the client sleeps
~100 ms per cycle (or ~10 ms in terminal mode).


## 5. SSL & Transport Layer (`sslsock.c`)

`open_socket()`:

1. Initializes the OpenSSL library and creates a context (`TLS_server_method()` /
`TLS_client_method()`).
2. Requires TLS ≥ 1.2.
3. Loads the CA file (`-a`, default `ca_cert.pem`); on the server side the CA list is also loaded
so the client certificate can be requested.
4. Loads the certificate (`-c`) and private key (`-k`), checks key/cert match, and enables
`SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`.
5. Verification:
  * **Server**: `SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT` — a valid client certificate
  signed by the CA is mandatory; `SSL_OP_IGNORE_UNEXPECTED_EOF` is set.
  * **Client**: `SSL_VERIFY_PEER`.
  * Verification depth is limited to 1 (only certificates signed directly by the CA are accepted).
6. Starts transport:
  * **Server**: `OpenConn()` binds to `INADDR_ANY:<port>` with `SO_REUSEADDR`, calls
  `listen(BACKLOG)`, opens the Modbus bus, inhibits motors, and enters `serverproc()`.
  * **Client**: enters `terminal()` (if `-T`) or `clientproc()`, which opens the optional backup
  RS‑485 device via `open_backup_tty()` and drives the non‑blocking SSL connection state machine
  `ssl_reconn_step()` (`RECONN_IDLE` → `RECONN_TCP_CONNECTING` → `RECONN_SSL_HANDSHAKE`) with
  `TCP_USER_TIMEOUT` set according to `--timeout`.

`read_string(ssl, buf, l)` reads one `\n`‑terminated line:

* Uses `SSL_peek()` to locate the newline without consuming data.
* If the buffer fills up before a newline, the pending data is discarded (`SSL_read` of `l` bytes)
and `0` is returned.
* Returns the number of bytes read (the trailing `\n` is replaced by `\0`), `0` if nothing is
available or the line is incomplete, and `-1` on disconnect/error. `SSL_ERROR_WANT_READ/WRITE` are
treated as “nothing yet”.


## 6. Protocol

Text, one message per line, `\n` terminator (trailing `\r` characters are stripped by the server).

### 6.1 Message forms

| Form | Meaning | Reply |
|---|---|---|
| `name` | getter | `name=value` |
| `name=value` | setter | `OK`, `BADVAL`, `BADKEY` or `FAIL` |
| `help` | list commands | one `command: description` line per command |
| empty line / comment | ignored | (no reply) |

The client side (`send_motor_command()`) distinguishes getters from setters by the presence of `=`,
and treats the four uppercase tokens above as setter results. In practice only `motnum`,
`motstatus`, `motspeed`, `motcurrent`, `speed`, and `stop` are actively sent by the background
client daemon.

### 6.2 Result codes

| Token | Enum | Meaning |
|---|---|---|
| `OK` | `RESULT_OK` | setter executed |
| `BADVAL` | `RESULT_BADVAL` | malformed or out‑of‑range argument |
| `BADKEY` | `RESULT_BADKEY` | unknown command |
| `FAIL` | `RESULT_FAIL` | command failed (e.g. motors not running) |
| *(no token)* | `RESULT_SILENCE` | internal: getter answer is sent as `key=value` or no answer at all |


## 7. Command reference

All commands are defined once in `handlers_list.h` and expanded into the server’s dispatch table.
**The list must be kept in alphabetical order** — the server looks commands up with a binary search
(`search_handler()`).

| Command | Access | Argument / answer | Description |
|---|---|---|---|
| `adc=N` | get | `N` → `value` | Read ADC channel `N` (0…7) |
| `forbidden` | get/set | `0`/`1` | Setter: `1` forbids dome operations (blocks motors), `0` permits. Getter: state of the `RELAY_BLOCK_MOTORS` relay (`1` = forbidden) |
| `inputs` | get | decimal mask | State of the 16 discrete inputs |
| `logprefix` | get/set | string ≤ 31 chars | Prefix of motor log files (`<prefix>_NN.log`) |
| `motcurrent` | get | amps | Current of the active motor |
| `motnum` | get/set | `0`…`9` | Number of the motor used by status/current/speed getters |
| `motspeed` | get | rev/min | Speed of the active motor |
| `motstatus` | get | `0`…`3` | Status of the active motor (see below) |
| `nmotors` | get | count | Number of motors whose status is not `OFF` |
| `relayon` | get/set | `N` / mask | Setter: turn relay `N` on. Getter: full relay state mask |
| `relayoff` | get/set | `N` / mask | Setter: turn relay `N` off. Getter: full relay state mask |
| `relayset` | get/set | mask | Setter: set/reset all relays at once by bit mask. Getter: state mask |
| `speed` | get/set | rev/min | Setter: speed setpoint, sign selects direction, `0` stops. Getter: current setpoint |
| `startlog` | action | — | Open per‑motor log files |
| `stop` | action | — | Stop all motors |
| `stoplog` | action | — | Close log files |

### Motor status values (`motors.h`)

| Value | Name | Meaning |
|---|---|---|
| 0 | `MOT_OFF` | no answer / disabled |
| 1 | `MOT_SLEEP` | stopped but ready |
| 2 | `MOT_RUN` | rotating |
| 3 | `MOT_ERROR` | drive fault |

`nmotors` counts all motors whose status differs from `MOT_OFF`.

### Relay / input bit masks (`io.h`)

Inputs (16 bits):

| Bit | Macro | Meaning |
|---|---|---|
| 0 | `INP_FLOOR1` | man on floor 1 |
| 1 | `INP_FLOOR2` | man on floor 2 |
| 2 | `INP_DOOR_OPENED` | door is open |
| 3 | `INP_OPEN_DOOR` | “open door” request |
| 4 | `INP_TEL_AT_NEST` | telescope is at the “nest” |

Relays (16 bits, only some are populated):

| Number | Macro | Meaning |
|---|---|---|
| 1 | `RELAY_OPEN_DOOR` | open the door |
| 2 | `RELAY_BLOCK_DOOR` | block the door |
| 3 | `RELAY_LIGHT` | turn on light |
| 4 | `RELAY_POWER` | turn on power socket |
| 5 | `RELAY_BLOCK_MOTORS` | block (inhibit) the motors |
| 10 | `RELAY_DOOR_UNLOCKED` | door is unlocked (turn on light) |


## 8. Server

### 8.1 Startup

`main()` → `sl_init()` → `parse_args()` → `start_daemon()` → `open_socket()` → `serverproc()`.

`parse_args()` converts certificate/key/CA paths to absolute form via `realpath()` and verifies
they are readable before daemonizing.

`start_daemon()` (in `daemon.c`) validates the port (1024…65535); optionally opens the log file;
installs signal handlers; checks for an already‑running instance via the PID file; then daemonizes
(unless compiled with `-DEBUG`) and runs the supervision loop:

* The **master** forks a child, waits for it, logs the child’s lifetime, and respawns after 5 s.
Logging is throttled if children die faster than 30 s.
* The **child** sets `PR_SET_PDEATHSIG = SIGTERM` (it is killed when the master dies), sets
`isrunning = TRUE` and runs `open_socket()`.

Signals: `SIGTERM`, `SIGINT`, `SIGQUIT` set `isrunning = FALSE` and exit (after removing the PID
file); `SIGPIPE` and `SIGTSTP` are ignored.

### 8.2 Main loop (`serverproc()`)

1. `motors_process()` — advance the motor state machine (one motor per call plus queued commands).
2. `io_process()` — read inputs/relays/ADC from the I/O board and apply the safety logic.
3. `poll(..., 1 ms)` over the listening socket, optional backup RS‑485 descriptor, and active
client slots.
4. **Backup RS‑485 channel**: `handle_backup_tty()` reads incoming bytes into a ring buffer,
extracts `\n`‑terminated lines, processes commands via `process_command_line()`, and writes replies
directly back to the serial port.
5. **Accepting SSL clients**: `accept4(..., SOCK_NONBLOCK)` allocates a `client_slot_t` (up to
`BACKLOG` = 10 simultaneous clients) and performs non‑blocking `SSL_accept()` bounded by
`--timeout`.
6. **Client I/O**: `handle_client_read()` reads one line and queues replies into a dynamically grown
per‑slot output buffer (`ssl_reply_cb()`, capped at `MAX_CLIENT_OUTBUF` = 64 KB).
`flush_client_outbuf()` drains the buffer via non‑blocking `SSL_write()`, dropping clients that
exceed the buffer limit or stall longer than `--timeout`.
7. **Safety watchdog**: if there are zero active SSL clients **and** the backup RS‑485 channel has
been silent for more than 5.0 seconds while motors are commanded to move, `motors_stop()` is
triggered automatically.

On exit the server closes all client SSL sessions, closes the backup TTY, stops all motors, and
closes the Modbus connection.

### 8.3 Motor control (`motors.c`)

* One Modbus RTU context for the whole process, shared with `io.c` via `io_set_ctx()`.
* **Shared‑memory‑like state** in the server: `motstates`, `n_working_motors`, speed/current
setpoints, and a bit‑flag word (`stop`, `change_speed`, `change_current`), all protected by
`statemutex`.
* **Setter path** (`motors_set_speedsetpoint()`, `motors_set_curntsetpoint()`, `motors_stop()`)
only sets flags; the actual bus traffic happens in `motors_process_m()`:
  * Commands are sent to the **broadcast** slave address 0 (`modbus_set_slave(ctx, 0)`) without
  checking the return code (impossible in broadcast mode).
  * `stop` → `CMD_STOP` on `REG_CMD`, setpoint zeroed.
  * Speed change: if `|speed| < SPEED_TOLERANCE` → `CMD_STOP`; otherwise write `REVMIN2FREQ(|speed|)`
  to `REG_FREQ_SET`, wait 20 ms, and write `CMD_FORWARD`/`CMD_REVERSE` to `REG_CMD`.
  * Setting a speed requires `n_working_motors ≥ MIN_WORKING_MOTORS` (1); otherwise `RESULT_FAIL`.
  * `|speed| > MAX_SPEED` (655 rev/min) → `RESULT_BADVAL`.
  * Changing the current setpoint is currently a stub (`change_current` is cleared without bus
  traffic).
* **Polling path**: each call selects one slave `MOTOR_ID(curN) = curN+1` and reads
`REG_STATUS_MAIN`, `REG_STATUS_EXT`, `REG_OUTPUT_FREQ`, `REG_OUTPUT_CURRENT`; converts to rev/min
and amperes; maps statuses:
  * `STATUS_CW`, `STATUS_CCW` → `MOT_RUN`
  * `STATUS_STOP` → `MOT_SLEEP`
  * anything else → `MOT_ERROR`
  * `STATUS_READY_MASK` absent in the extended status → forced `MOT_ERROR`; an attempt is made to
  reset the fault with `CMD_RESET_FAULT`.
  * After `MAX_ERRORS` (5) consecutive bus errors the motor is marked `MOT_OFF`.
* `count_motors()` recomputes `n_working_motors` after each full sweep.

### 8.4 Motor logging

`start_log()` opens `<mldir>/<prefix>_NN.log` (in `"w"` truncate/create mode) for each motor
(default prefix `motor`, default directory `/tmp`). Each poll writes `time<TAB>speed<TAB>current`,
but only while the motor is `MOT_RUN`. `stop_log()` closes them. Prefixes are validated
(`set_logfile_prefix()` rejects `/`, `%`, control characters and non‑ASCII, and limits length to
31).

### 8.5 Emulation mode

With `--emulation` the server skips the serial port and uses `motors_open_e()` /
`motors_process_e()`:

* All motors start in `MOT_SLEEP`; `n_working_motors = 10`.
* Speed ramps linearly toward the setpoint with `EMUL_ACCEL` (10000 min⁻²); current equals the
current setpoint while accelerating and 0.6 × setpoint when at speed.

### 8.6 I/O board (`io.c`)

* The board is addressed by `G.io_ID`; if it is < 1 or the Modbus context is missing,
`io_process()` does nothing.
* Each pass reads 16 inputs, 16 relay outputs and 8 ADC registers, updates the cached state under a
mutex, then runs the interlock logic.
* **Inputs → relays** (`chk_inputs()`):
  * Any of `FLOOR1`, `FLOOR2`, `DOOR_OPENED` → door unblocked and unlocked, motors blocked, light on.
  * `TEL_AT_NEST` → door unblocked/unlocked, and if `OPEN_DOOR` is asserted the door is opened and
  the motors blocked.
  * Otherwise the door is blocked and locked; if somebody is on the nest without the telescope, the
  open‑door request is honoured.
* **Relays → relays** (`chk_relays()`): protected relays (`RELAY_BLOCK_MOTORS`, `RELAY_BLOCK_DOOR`)
are stripped from user `OnFlags`/`OffFlags` masks before applying; motors blocked ⇒ light on,
otherwise off.
* Public API: `io_read_inputs()`, `io_read_relays()`, `io_read_adc()`, `io_relay_on()`,
`io_relay_off()`, `io_set_relays()`.
* At server start, `io_set_relays(0)` turns everything off and then `RELAY_BLOCK_MOTORS` is
switched on (inhibit by default).


## 9. Client

### 9.1 Connection setup & failover

At least one transport (`--server` or `--backupdev`) must be specified.

* `clientproc()` / `terminal()` open the optional backup RS‑485 port (`open_backup_tty()`) and
initiate a non‑blocking SSL connection (`ssl_reconn_step()`). `clientproc()` waits up to
`reconn_timeout` for the initial SSL handshake before falling back to RS‑485.
* `send_motor_command()` sends requests over SSL when connected, or over the half‑duplex RS‑485
port (flushing stale RX bytes before writing and increasing the reply timeout by 2.5×). If SSL
write, read, or reply timeout fails, SSL is immediately dropped and the command is retried over
RS‑485 if configured.
* In daemon mode, `clientproc()` attaches the shared memory block (`get_shm_block(&sdat, ClientSide)`
— aborts if missing), opens command queues (`mcmd`, `ocmd`, `ucmd`), and publishes
`DomeSEW_N = MOTORS_AMOUNT`.

### 9.2 Background (daemon) mode — `clientproc()`

Every ~100 ms:

1. If SSL is disconnected and `--server` is set, advance `ssl_reconn_step()` (spending up to 200 ms
per cycle to restore the TLS session).
2. `process_system(&conn)`:
  * **SHM watchdog**: if `M_time` lags more than `T_sync_lost` behind wall time, or
  `check_shm_block()` fails, the client tolerates 9 failures and exits on the 10th.
  * **Model mode**: if the SHM reports `UseModel == FullModel`, the client logs a warning once, sends
  an emergency stop, and suspends control until the model mode ends.
  * **Server liveness** (unless `--emulation`): `kill(ServPID, 0)`; terminates the client if the
  main BTA server process is dead.
  * **Motor polling**: round‑robin over 10 motors with 4 commands each — `motnum=N`, `motstatus`,
  `motspeed`, `motcurrent`. The active‑motor data feed the `SEWD` variables (`statusSEWD`,
  `vel_SEWD`, `currentSEWD`) for `indexSEWD`.
  * After the full sweep, the **common state** is computed: status = maximum over motors,
  speed/current = mean over `MOT_RUN` motors. Transitions between “all off” and “any running”
  generate `MesgFault`/`MesgInfor` messages to the GUI; an unresponsive motor in error state
  generates `MesgWarn`.
  * `chk_dome_speed()`: translates the SHM `Dome_Speed` state (`D_Off`, `D_Lplus/Lminus`,
  `D_Mplus/Mminus`, `D_Hplus/Hminus`) into ±`LSpeed`/`MSpeed`/`HSpeed` (±71/350/610 rev/min),
  updates `speedSEWD`, and verifies the setpoint by reading back `speed`. The command is (re)sent
  every `speedchk_interval` seconds until the measured speed is within `SPEED_TOLERANCE` of the
  setpoint. `D_Locked` forces a stop.
3. Drain and log any unsolicited data from the active transport.

On exit: `stop_all()` sends `stop` up to 5 times (100 ms apart); if all attempts fail, an error is
logged; otherwise `Dome_Speed` and `speedSEWD` are reset.

### 9.3 Terminal mode — `terminal()`

Enabled by `-T`. Runs interactively before daemonizing:

* Displays a transport‑aware prompt: `SSL> `, `RS485> `, or `(connecting...)> `.
* Automatically reconnects SSL in the background when `--server` is given, and fails over to
RS‑485 (resending the last command) if an SSL reply times out.
* Every reply line is printed as `< reply`.
* `Ctrl‑D` ends the session.

The shared memory block and automatic motor polling are **not** used in this mode.


## 10. ESQ‑770 frequency converter interface (`esq770.h`)

| Register | Address | Access | Contents |
|---|---|---|---|
| `REG_CMD` | 0x2000 | RW | Command |
| `REG_FREQ_SET` | 0x3000 | RW | Frequency setpoint (0.01 Hz) |
| `REG_TORQUE_LIMIT` | 0x3006 | RW | Torque limit |
| `REG_BRAKE_TORQUE_LIMIT` | 0x3007 | RW | Brake torque limit |
| `REG_STATUS_MAIN` | 0x6000 | R | Main status |
| `REG_STATUS_EXT` | 0x6001 | R | Extended status |
| `REG_OUTPUT_FREQ` | 0xA201 | R | Output frequency × 100 |
| `REG_OUTPUT_CURRENT` | 0xA204 | R | Output current × 10 |
| `REG_MOTOR_SPEED` | 0xA205 | R | Speed (depends on settings) |

Commands (`REG_CMD`): `CMD_FORWARD` = 1, `CMD_REVERSE` = 2, `CMD_STOP` = 5, `CMD_FAST_STOP` = 6,
`CMD_RESET_FAULT` = 7.

Main status (`REG_STATUS_MAIN`): `STATUS_CW` = 1, `STATUS_CCW` = 2, `STATUS_STOP` = 3, `STATUS_ERR`
= 4, `STATUS_LOW_V` = 5. Extended status bit `STATUS_READY_MASK` = 0x01.

Conversions (4‑pole motor, 100× scale):

```c
REVMIN2FREQ(r) = (uint16_t)(100. * r / 15.)   /* rev/min → register */
FREQ2REVMIN(f) = (f * 15.) / 100.             /* register → rev/min */
current[A]     = register / CURRENT_SCALE     /* CURRENT_SCALE = 10 */
```

Because the frequency register is 16‑bit, the maximum representable speed is 655.35 rev/min
(`MAX_SPEED = 655`).


## 11. Command line options

Defined in `cmdlnopts.c`; configuration files (`-C`) use the same names and take precedence over
the command line. `-v`, `-v2`, `-v3` raise the log level to MSG, DBG and ANY respectively (default
WARN).

### Common

| Option | Argument | Default | Description |
|---|---|---|---|
| `-h`, `--help` | — | — | show help |
| `-l`, `--logfile` | file | — | write logs to this file |
| `-P`, `--pidfile` | file | `/tmp/domeserver.pid` / `/tmp/domeclt.pid` | PID file |
| `-c`, `--certificate` | file | `server_cert.pem` / `client_cert.pem` | SSL certificate |
| `-k`, `--key` | file | `server_key.pem` / `client_key.pem` | SSL private key |
| `-p`, `--port` | string | `4444` | TCP port |
| `-v`, `--verbose` | int (optional) | 0 | verbosity level |
| `-a`, `--ca` | file | `ca_cert.pem` | CA certificate |
| `-t`, `--timeout` | double | 5 s | network timeout (handshake, write, command reply) |
| `-C`, `--conffile` | file | — | configuration file |
| `-b`, `--backupdev` | file | — | backup RS‑485 device path (e.g. `/dev/ttyS1`) |
| `-B`, `--backupspeed` | int | 9600 | backup RS‑485 speed |
| `-F`, `--backupfmt` | string | `8N1` | backup RS‑485 format (e.g. `8E2`, `8N1`) |

Certificate, private key, and CA paths are canonicalized via `realpath()` and checked for read
access during argument parsing before daemonization.

### Server only

| Option | Argument | Default | Description |
|---|---|---|---|
| `-e`, `--emulation` | — | off | emulation mode (no hardware) |
| `-d`, `--serialdev` | file | — | RS‑485 device path |
| `-s`, `--serialspeed` | int | — | serial port speed |
| `-D`, `--mldir` | dir | `/tmp` | directory for motor log files |
| `-i`, `--ioid` | int | −1 | Modbus ID of the I/O board (disabled if < 1) |

### Client only

| Option | Argument | Default | Description |
|---|---|---|---|
| `-M`, `--mottmout` | double | 10 s | interval for re‑sending the speed command until it is reached |
| `-s`, `--server` | host | — | server hostname or IPv4 (required unless `-b` is given) |
| `-L`, `--lostsync` | double | 5 s | shared‑memory “lost synchronization” timeout |
| `-e`, `--emulation` | — | off | run even if the SHM reports emulation mode |
| `-T`, `--terminal` | — | off | interactive terminal mode |
| `-R`, `--reconn` | double | 10 s | socket reconnect interval, s |

Note that `-s` has different meanings in the server (`serialspeed`) and client (`server`) builds —
the option tables are compiled conditionally.


## 12. Tuning constants

`motors.h` / `esq770.h` / `sslsock.h` / `server.c`:

| Constant | Value | Meaning |
|---|---|---|
| `MOTORS_AMOUNT` | 10 | number of drives |
| `START_ID` / `MOTOR_ID(n)` | 1 / `n+1` | Modbus slave addresses |
| `MIN_WORKING_MOTORS` | 1 | minimum motors to allow a speed setpoint |
| `MAX_ERRORS` | 5 | consecutive bus errors before a motor is `MOT_OFF` |
| `MAX_SPEED` | 655 | rev/min |
| `SPEED_TOLERANCE` | 0.01 | rev/min |
| `MAX_CURRENT` / `DEFAULT_CURRENT` | 15 / 10 | A |
| `LSpeed` / `MSpeed` / `HSpeed` | 71 / 350 / 610 | rev/min presets |
| `MODBUS_RESPONSE_TIMEOUT` | 100000 | µs |
| `EMUL_ACCEL` | 10000 | min⁻² |
| `BACKLOG` | 10 | max simultaneous SSL clients |
| `IOBUF_LEN` | 256 | protocol line buffer size |
| `MAX_CLIENT_OUTBUF` | 65536 | max queued output bytes per SSL client (64 KB) |


## 13. Client ↔ shared memory integration

The client depends on the `bta_shdata.[ch]` module that provides:

* `sdat` — the shared `struct` (mode, `atflag`, `Dome_Speed`, `D_Locked`, `DomeSEW_N`, `indexSEWD`,
  `statusSEWD`, `vel_SEWD`, `currentSEWD`, `speedSEWD`, `M_time`, `UseModel`, `ServPID`, …);
* command queues `mcmd`, `ocmd`, `ucmd` (motor / observer / user commands);
* helpers `get_shm_block()`, `check_shm_block()`, `get_cmd_queue()`;
* `SendMessage()` with `MesgWarn`, `MesgFault`, `MesgInfor` message classes for the GUI.

The client writes the shared block (`mode |= 0200`, i.e. write access, `atflag = 0`) and publishes
`DomeSEW_N`. If the block cannot be attached, the client logs the error and aborts.


## 14. Notes and caveats

* **Command order is significant.** `handlers_list.h` must remain alphabetically sorted; the server
uses binary search over the expanded table.
* **The `EBUG` macro** is produced by the Makefile’s `-DEBUG` flag (GCC parses it as `-D EBUG`).
Debug builds therefore enable extra `printf` traces in `io.c`, `motors.c`, etc., and disable
daemonization (`#ifndef EBUG` around `sl_daemonize()`), which is handy for running under a
debugger.
* **Setters vs. getters** are distinguished purely by the presence of `=`. `startlog`, `stop`,
`stoplog` are actions; any `=value` they receive is ignored.
* The relay getters of `relayon`, `relayoff`, `relayset` are identical (they all return the full
relay mask); the setter forms differ.
* `RELAY_BLOCK_MOTORS` and `RELAY_BLOCK_DOOR` are protected in `chk_relays()` from direct
modification via `relayon`/`relayoff`/`relayset` (use `forbidden=0|1` for motor inhibition).
* The server **broadcasts** motion commands (slave 0) and therefore does not verify their
execution; confirmation happens only indirectly through the client’s periodic speed polling and
re‑sending.
* Motor speed commands are accepted only when at least `MIN_WORKING_MOTORS` drives are alive;
otherwise `RESULT_FAIL` is returned.
* `read_string()` silently drops a line that does not fit into `IOBUF_LEN`; keep this buffer limit
in mind for custom clients.
* The I/O board’s safety logic runs before the relay state is refreshed, so user relay requests
issued in the same iteration may be overwritten by the interlock rules on the next pass.


## 15. License

This repository is provided under the GNU General Public License v3 or later. Full text of the
GPLv3 is available at https://www.gnu.org/licenses/gpl-3.0.html.
