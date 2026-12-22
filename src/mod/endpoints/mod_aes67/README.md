# mod_aes67

`mod_aes67` exposes configured IPv4 multicast RTP audio streams as FreeSWITCH
endpoint channels. Each configured stream has one blocking receive worker and
one cadence-paced transmit worker; the workers exchange audio with endpoint
channels through bounded per-channel rings. Receive waits on a socket with a
100 ms timeout rather than polling continuously. Ring overruns discard the
oldest samples, while transmit underruns are filled with silence.

## Build

The module has no external audio or PTP build dependency.

- Linux: enable `applications/mod_ptp` and `endpoints/mod_aes67` in
  `modules.conf`, then run `./bootstrap.sh`, `./configure`, and build/install
  both modules.
- Windows: build `src\mod\endpoints\mod_aes67\mod_aes67.2017.vcxproj` from
  `Freeswitch.2017.sln`. Build/install `mod_ptp.2017.vcxproj` separately first.

## Configuration and dialing

Copy `conf/aes67.conf.xml` to `conf/autoload_configs/aes67.conf.xml` and enable
`mod_aes67` in the module loading configuration. Install `mod_ptp`'s configuration
and load `mod_ptp` before `mod_aes67`; AES67 refuses to load if the monitor is
missing. This is a load-time dependency, not a PTP lock check or an unload guard.
Keep the monitor loaded while AES67 is in use. Each stream has a configured
multicast group and UDP port, sample rate, channel count, wire format, packet
time, RTP payload type, optional local IPv4 interface, and TAI-UTC offset.
Supported FreeSWITCH PCM rates are 44100 and 48000 Hz. Packet time must yield a
whole number of samples and an RTP payload no larger than 1400 bytes. The
example's 48 kHz, stereo, L32, 1 ms payload is 384 bytes.

Originate one FreeSWITCH channel per configured stream channel:

```text
originate aes67/studio/1 &park()
originate aes67/studio/2 &park()
```

Channel numbers are one-based. A channel can be attached to only one active
FreeSWITCH session at a time. A stream expects one RTP sender (SSRC); packets
with an old sequence number are discarded. The module currently uses a static
configuration and does not generate or parse SDP, perform sequence reordering,
or implement an adaptive jitter buffer. Configure the remote sender's dynamic
payload type, channel count, sample rate, multicast group, and packet time to
match this module.

L16 and L24 are big-endian linear PCM. L32 is also accepted as signed,
two's-complement 32-bit big-endian PCM on the wire. L32 is a configured
extension here, not a claim that every AES67 peer supports an L32 SDP encoding;
confirm the peer's payload signaling and format support. FreeSWITCH's L16
endpoint boundary is 16-bit, so L32 input is reduced by retaining the
most-significant 16 bits and output is expanded by appending 16 zero bits; the
lower 16 bits cannot be retained through a normal FreeSWITCH audio channel.

## PTPv2 clock

The module does not implement a PTP daemon or become a grandmaster. PTP must be
configured separately to discipline the operating-system clock on the network
interface used for AES67, and should be locked before the module starts a stream.
The RTP timestamp clock is anchored to the host wall clock plus the configured
`tai-utc-offset`, then advanced by the exact sample count in each packet; packet
pacing uses a software timer. Keep the offset current for your PTP domain; the
example uses 37 seconds. The module does not inspect PTP lock/quality or correct
audio sample-clock drift, so verify synchronization and playout with your AES67
equipment.

The required `mod_ptp` module provides read-only `ptp status` / `ptp status json`
and `ptp::status` change events. On Linux it queries linuxptp management datasets;
on Windows it reports W32Time service and configured PtpClient provider settings,
not grandmaster or lock telemetry. It does not gate streams, change this
endpoint's timers, or prove that the host/audio clock is synchronized.

- Windows 10 October 2018 or later and Windows Server 2019 or later include a
  W32Time PTPv2 subordinate. Configure and validate that service for the same
  PTP domain/profile as the media network ([Microsoft setup guidance](https://github.com/microsoft/W32Time/tree/master/Precision%20Time%20Protocol)).
- Linux commonly uses [`linuxptp`](https://github.com/richardcochran/linuxptp):
  configure `ptp4l` for the NIC/domain/profile; use `phc2sys` when the NIC
  hardware clock must be synchronized to the system clock. Install and configure
  those services independently of FreeSWITCH.

PTP accuracy depends on NIC timestamp capabilities, switch configuration,
network topology, and the sender/receiver profile. The endpoint currently
supports IPv4 multicast and does not claim complete AES67 conformance.
