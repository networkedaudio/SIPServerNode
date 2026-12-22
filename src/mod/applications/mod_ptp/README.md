# mod_ptp

Read-only PTP monitoring for Windows and Linux. This module does not implement a
PTP daemon, change clock settings, register a timer, or change media pacing.
Keep clock discipline under the operating system's time services.

## Build and enable

- Linux: enable `applications/mod_ptp` in `modules.conf`, regenerate the build
  files with `./bootstrap.sh`, configure, and run `make mod_ptp`.
- Windows: build `mod_ptp` before loading AES67.
- Ensure `ptp.conf.xml` is in the active FreeSWITCH configuration directory's
  `autoload_configs` subdirectory. A sample is provided in
  `conf/vanilla/autoload_configs/ptp.conf.xml` at the repository root. If the
  runtime configuration directory already exists, copy the sample there without
  overwriting any existing settings.
  Run `reloadxml` after adding or changing the file, then load or reload
  `mod_ptp`, or enable its commented entry in `modules.conf.xml` and restart.

AES67 requires this module to be loaded first. Enable the PTP loading entry
before AES67 and keep the monitor loaded while AES67 is in use. The requirement
checks module presence at load time, not synchronization or clock quality.

Commands: `ptp status` and `ptp status json`. Commands read a cached snapshot;
provider queries run on a background thread. Errors are reported in the snapshot
and logged on transitions. JSON uses `null` for unknown values, never a fabricated
zero or a claim that the host is synchronized. `available` means the monitoring
query succeeded, not that the clock is locked. `sampled_at_unix_us`, `age_ms`, and
`stale` describe freshness of the last attempt, including failed attempts.
A snapshot becomes stale after twice the poll interval plus five seconds.

## Linux

The module sends PTPv2 management GET requests directly over a Unix datagram
socket; it needs neither a linked linuxptp library nor a subprocess. The default
`socket-path` is `/var/run/ptp4lro`, linuxptp's read-only socket. For a version
without that socket, explicitly configure `/var/run/ptp4l`; the module still
sends GET only. Ensure the FreeSWITCH service account can access the socket.
The client binds a private temporary socket directory and removes it after each
poll. Restrict access to the management socket to trusted local processes.

Configure `domain` (0-255), `transport-specific` (0-15), and `port-number`
(1-65534) to match the daemon. A poll queries DEFAULT_DATA_SET, CURRENT_DATA_SET,
PARENT_DATA_SET, TIME_PROPERTIES_DATA_SET, and PORT_DATA_SET for that port.
The reported clock quality and priorities describe the grandmaster, not the
local clock. Offsets are nanoseconds, decoded from signed scaled-nanosecond
values. UTC offset is reported only when the daemon marks it valid.

`query-timeout-ms` is 50-1000 ms per GET (default 200); a poll has five GETs.
Unresponsive providers therefore cannot block API calls. Invalid, truncated,
management-error, wrong-port, or mixed-server replies fail the entire snapshot.
Unrelated sequence/domain/target replies are ignored within the bounded timeout.
Authenticated management TLVs are not supported. The five datasets are separate
observations, not an atomic daemon snapshot.

`tracking` means the selected port reports SLAVE, not that a measured lock
threshold was met. `master` means that port reports MASTER. Configure `ptp4l`
and, where needed, `phc2sys` externally. A synchronized NIC PHC does not prove
that the system clock or audio sample clock is synchronized;
`system_clock_synchronized` remains unknown.

## Windows

The backend reads W32Time service state and
`HKLM\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\PtpClient`
without modifying either. It exposes the provider's `Enabled` DWORD and its
native registry settings (DWORD and string values); unsupported registry value
types appear as `null`. Strings are converted to UTF-8. This is configured
provider information, not telemetry proving that W32Time currently selected PTP.
Missing providers, access failures, malformed settings, and oversized settings
are explicit errors. A stopped service or disabled provider is visible even
when the settings query succeeds.

Grandmaster identity, active domain, port state, offset, UTC offset, and clock
quality are unavailable through this backend and remain `null`;
`synchronization` is `unknown`. Do not infer PTP lock from a running service or
an enabled provider. Configure and validate Windows PTP independently.

## Events and AES67

`CUSTOM ptp::status` is emitted on the first observation and on changes to query
availability, service state, provider enablement, PTP port state, grandmaster,
or error. The body has the same JSON schema as `ptp status json`; headers include
`PTP-Backend`, `PTP-Synchronization`, and `PTP-Grandmaster`. Consumers can subscribe
without coupling the monitor to an endpoint.

The current AES67 endpoint is not gated or retimed by this module. Its host-clock
anchoring and software pacing remain unchanged. Any future synchronization gate
or PTP-aligned timer must be explicitly opt-in; a timer alone cannot correct an
independent audio sample clock.

## Tests

`make check` in this module directory runs portable protocol checks without a
PTP daemon. On Windows, building `test_ptp_management.2017.vcxproj` runs the same
checks as a post-build step. Tests cover GET encoding, all five datasets, signed
fractional offsets, UTC flags, malformed/truncated packets, management errors,
and unrelated replies. Live provider and clock-quality validation still require
a Windows PTP setup and a Linux host running linuxptp.
