# Legacy System Pipes (`//emulator/plugin/legacy/system_pipes`)

## Role

Android API 24 to 30 system images ship the legacy AOSP/Goldfish RIL
(`libreference-ril.so` on API 24 to 28, `libgoldfish-ril.so` on API 29 and 30).
That RIL does not read AT commands from the `modem` virtio-serial port; it
opens `pipe:qemud:gsm` on `goldfish_pipe` and speaks raw AT commands directly
(without the 4-hex-digit QEMUD frame prefix).

`GsmPipePlug` serves `pipe:qemud:gsm` in-process by framing incoming guest
bytes through `AtFramer` into `LegacyModem` (`//emulator/plugin/legacy/modem`)
and writing responses and unsolicited notifications back to the guest pipe.

## Data Flow

```text
Guest rild  <-- pipe:qemud:gsm (raw AT) -->  GoldfishPipeDevice (QEMU BQL)
                                                   |
                                            HalPlug / HalSocket
                                                   |
                                           GsmPipePlug (client_loop)
                                                   |
                                     AtFramer <-> LegacyModem (mu_ leaf lock)
```

## Threading and Lifecycle

1. `RegisterGsmPipeService()` registers a `HalPlug` factory under service name
   `"gsm"`. When the guest opens `pipe:qemud:gsm`, the factory runs on the QEMU
   thread (under BQL) and only constructs `GsmPipePlug` holding a
   `std::shared_ptr<LegacyModem>`.
2. `ConnectorRegistry` dispatches `OnConnect()`, `OnReceive()`, and `OnClose()`
   on `client_loop`; the plug checks that with `DCHECK`.
3. `OnConnect()` registers an unsolicited output sink on `LegacyModem` that
   copies the payload and posts delivery back onto `client_loop` through a
   `std::weak_ptr<GsmPipePlug>`. `LegacyModem::mu_` is never held while
   invoking the sink, and `Socket()->Send()` only executes on `client_loop`.
4. On guest pipe close or reconnect (such as `rild` restart or snapshot load),
   the old plug unregisters its sink in `OnClose()` (or `~GsmPipePlug()`) and
   the new plug registers a fresh sink, resetting per-connection milestone logs.

## Snapshots

`GsmPipePlug` keeps the `HalPlug` default `SupportsSnapshot() == false`, and a
snapshot does not contain `LegacyModem` state. `goldfish_pipe` therefore saves
the channel as closed. After a snapshot load the guest RIL gets an I/O error on
`pipe:qemud:gsm`, opens the pipe again, and repeats its initialization against
the modem of the running emulator process. Radio, registration, SIM, and
data-call state are those of the running process, not of the saved guest, and
the guest has no service until the RIL has initialized again. The QEMU-based
emulator saved and restored its modem state (`amodem_state_save()`,
`amodem_state_load()`).

## Activation (API 24 to 30)

`UsesLegacyGsmPipe(api_level)` in `//emulator/launcher:constants` selects this
path for API 24 to 30 (`api_level > 0 && api_level < 31`):

1. `AvdExtendedUniverse` creates one `LegacyModem` configured from
   `AvdProperties` (`timezone`/`host_timezone`, `serial_number`, `legacy_wifi`,
   `snapshot_update_time`) and registers `"gsm"` via `RegisterGsmPipeService()`.
   `OnPostLoad()` calls `LegacyModem::OnSnapshotLoaded()`: with
   `-no-snapshot-update-time`, the initialization that the RIL repeats after
   the load (see Snapshots) gets no `%CTZV:` time update.
2. `Launcher` skips starting the Cuttlefish `ModemSimulatorService` for API 24
   to 30.
3. `LaunchQemu` keeps the `modem` virtio-serial port attached to a `null`
   chardev (`-chardev null,id=modem -device virtserialport,chardev=modem,name=modem`)
   so QEMU's virtio-serial port map stays identical for snapshot loading.
