# mod_ivcore

A FreeSWITCH endpoint module that bridges FreeSWITCH channels to an
IVC/IVP intercom matrix (Pliant Technology Eclipse series or similar).

The module is a C implementation of the
[IVCore](https://github.com/networkedaudio/IVCore) C# library. Every
wire-format decision — TCP login, IVP UDP framing, IE serialisation, and
codec flags — is derived directly from the C# source.

---

## Source files

| File | Purpose |
|---|---|
| `mod_ivcore.h` | Shared header: ring-buffer helpers, IVP frame structs, card/port config structs, per-channel state (`ivcore_channel_t`), module globals |
| `mod_ivcore.c` | FreeSWITCH module entry points, channel lifecycle, dial-string parsing, config loader, and media bridge |
| `ivp_transport.h` | Public API for TCP login and UDP media transport |
| `ivp_transport.c` | TCP login handshake, UDP socket management, IVP protocol/media frame serialisation, and receive loop |
| `ivp_hdlc.c`, `ivp_dpi.c` | HDLC framing and DPI signalling support |
| `conf/ivcore.conf.xml` | Module configuration — cards, ports, codec, and dial-string documentation |
| `Makefile.am` | FreeSWITCH Autotools module build |
| `mod_ivcore.2017.vcxproj` | Visual Studio project for the FreeSWITCH Windows solution |

---

## Architecture

```
FreeSWITCH dialplan
      │  bridge data="ivcore/<card>/<port>/<number>"
      ▼
channel_outgoing_channel()
      │  parse_dialstring()  →  ivcore_card_find() / ivcore_port_find()
      │  ivcore_channel_alloc()
      ▼
ivp_tcp_login()          — TCP handshake with IVC card (CPUApp)
      │  returns UDP server address
      ▼
ivp_udp_open()           — bind local UDP socket
ivp_send_new()           — IVP NEW frame (credentials, codec IEs)
      │
      ├─► ivp_recv_loop()  [background thread]
      │       reads IVP media/protocol frames from UDP
      │       writes encoded payload bytes → rx_ring
      │
      ├─► channel_read_frame()   [FreeSWITCH read thread]
      │       drains rx_ring → switch_frame_t → FreeSWITCH
      │
      └─► channel_write_frame()  [FreeSWITCH write thread]
              FreeSWITCH encoded frame → ivp_send_media() → UDP
```

**Key design points:**

- One SPSC lock-free ring buffer per direction per channel (`rx_ring`,
  `tx_ring`).  The ring buffer stores **encoded** bytes (G.711/G.722)
  rather than PCM, so no codec transcoding happens inside the module —
  FreeSWITCH owns codec negotiation.
- The TCP socket is kept open after login; the IVC card uses it to
  detect port presence (closing = port offline).
- TCP login wire format is selected per-port by the `type=` attribute:
  - **LQ/SIP/Mobile** (`lqsip`, `lq4`, `mobile`): 74-byte format,
    `LqInterfaceLoginAttempt` (0x1B), panel type 0x8110, handles
    `LqInterfaceLoginResponse` (0x1A) and uses the server-assigned
    `ConnectUsername` as the IVP username.
  - **Standard panel** (`panel`): 56-byte format,
    `PanelLoginAttempt` (0x0B), panel type 0x8012.
  - **IVC Direct** (`direct`): standard 56-byte login with panel type 9;
    both the login panel name and the `client_ivr.<username>` IVP identity
    derive from the configured username instead of fixed defaults.
  - Default is `lqsip`.
- `connection-mode` chooses receive behavior per port:
  - `client` (default): receive premixed audio directly.
  - `node`: receive IVR/N-loudest source packets and mix them locally to mono.
- UDP first requests the configured `udp-port` locally and advertises the
  actual bound port in the login request. If another channel already owns
  that port, it falls back to an ephemeral port to support concurrent calls.
  Unusable advertised media addresses fall back to the resolved login host;
  private advertised addresses also fall back when the login host is public.

---

## Configuration

Copy `conf/ivcore.conf.xml` to
`$FS_ROOT/conf/autoload_configs/ivcore.conf.xml`.

```xml
<configuration name="ivcore.conf" description="IVC/IVP Intercom Endpoint">
  <cards>
    <card name="default">
      <param name="login-ip"  value="10.0.0.1"/>
      <param name="tcp-port"  value="6001"/>
      <param name="udp-port"  value="6001"/>
      <param name="context"   value="default"/>
      <param name="codec"     value="u"/>   <!-- u=µ-law  a=A-law  g=G.722  p=PCM -->
      <param name="ptime"     value="20"/>

      <!-- type: lqsip (default) | lq4 | mobile | panel | direct -->
      <!-- connection-mode: client (default) | node -->
      <port name="op1" username="example" password="example" type="lqsip"/>
      <!-- Direct uses this configured username for the login name and client_ivr.<username> identity. -->
      <!-- <port name="direct1" username="operator" password="example" type="direct"/> -->
    </card>
  </cards>
</configuration>
```

### Dial string format

```
ivcore/<called_number>                      uses card "default", first port
ivcore/<card-name>/<called_number>          uses named card, first port
ivcore/<card-name>/<port-name>/<called_number>
```

### Dialplan example

```xml
<extension name="intercom-out">
  <condition field="destination_number" expression="^ivc-(.+)$">
    <action application="bridge" data="ivcore/default/op1/$1"/>
  </condition>
</extension>
```

---

## Build

### Linux

`mod_ivcore` is part of the FreeSWITCH Autotools build and is enabled in the
default `modules.conf` template. Run the normal source-tree build:

```sh
./bootstrap.sh
./configure
make mod_ivcore
```

### Windows

`mod_ivcore` is already included under Endpoints in `Freeswitch.2017.sln`.
Build `mod_ivcore` in the desired platform/configuration. The module project
uses the FreeSWITCH module property sheets and links Winsock (`ws2_32.lib`);
its transport uses a pointer-width-safe `SOCKET` on Windows and POSIX sockets
on Linux.

---

## Current scope

The endpoint currently supports outbound calls. Inbound IVC/IVP NEW frames
are not yet translated into FreeSWITCH inbound sessions; supporting that
path requires session creation, dialplan routing, and an ACCEPT response.

---

## Reference: C# source mapping

| C file | C# source |
|---|---|
| `ivp_transport.c` — login | `Protocol/TcpLoginClient.cs`, `Protocol/LoginMessages.cs` |
| `ivp_transport.c` — frames | `Protocol/IvpFrames.cs` (`IvpProtocolFrameHeader`, `IvpMediaFrameHeader`, `IvpIeHelper`) |
| `ivp_transport.c` — UDP | `Protocol/IvpUdpTransport.cs` |
| `mod_ivcore.h` — codec flags | `Protocol/IvcConstants.cs` (`IvpAudioCodec`) |
| `mod_ivcore.h` — ring buffer | `Audio/AudioPipeline.cs` (bounded channel, DropOldest) |
| `conf/ivcore.conf.xml` — device types | `Devices/DeviceTypes.cs` (`SipTelephoneDevice`, `LqDevice`, etc.) |
