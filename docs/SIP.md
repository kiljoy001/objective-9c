# SIP, SDP and RTP in the O9 stdlib

Signalling is SIP (RFC 3261) text, and media is RTP (RFC 3550) on a
separate UDP socket; both are reachable from `.o9` code with no helper
binary, no webfs mount and no 9front service.  `stdlib/e2e_sip_call.o9`
places a real call through a FreeSWITCH peer: REGISTER, INVITE with SDP,
PCMU over RTP, BYE.

## Files

| file | what | lines |
|---|---|---|
| `stdlib/sip.o9` | URIs, messages, MD5 digest, UDP transport, REGISTER, INVITE/ACK/BYE | 979 |
| `stdlib/sdp.o9` | one-audio-stream offer and answer | 109 |
| `stdlib/rtp.o9` | RTP header and payload | 77 |
| `stdlib/g711.o9` | G.711 mu-law | 48 |
| `stdlib/audio.o9` | PCM sink over TCP | 41 |

SIP and SDP are text and arrive as inert strings; RTP is opaque payload and
is built with `Bytes` because `chr()` is UTF-8 and must not encode header
bytes above 0x7f.

## What is real

- **`SipMessage`** parse/serialize with case-insensitive header lookup and
  folded continuation lines; parsing takes CRLF or bare LF, `text()` writes
  CRLF.
- **`SipURI`** parses `sip:` and `sips:` URIs and prints them back,
  omitting the port when it is the scheme default.
- **`SipDigest`** MD5 digest auth per RFC 2617, with `qop=auth`.
- **`SipTransport`** over a connected UDP socket, with a four-send retry
  loop and provisional responses skipped.
- **`SipRegister`** REGISTER with 401/407 digest and an `Expires` value.
- **`SipInvite`** INVITE with an SDP body, 401/407 digest, ACK for the 2xx,
  the answer's media address, and BYE.
- **`SdpOffer`** / **`SdpAnswer`** for one audio stream: G.711 plus
  telephone-event.
- **`RtpPacket`** 12-byte header and payload, both directions.
- **`G711`** mu-law encode/decode with the standard segment algorithm.
- **`AudioSink`** signed 16-bit little-endian PCM to a TCP endpoint.

## Classes

### SipURI

`parse(text)` fills `scheme`, `user`, `host`, `port` and `params`; `text()`
rebuilds the URI, leaving the port out when it is 5060 for `sip` or 5061 for
`sips`.  A missing port defaults to those values.

```o9
u = new SipURI();
print("uri ", u.parse("sip:alice@example.com:5070;transport=udp"),
    " host ", u.host, " port ", u.port, " user ", u.user,
    " params ", u.params, "\n");
print("uritext ", u.text(), "\n");
```

### SipMessage

`parse(raw)` reads a start line, ordered headers and a body; `text()`
serializes with CRLF.  `addHeader` appends, `setHeader` replaces the first
case-insensitive match and returns true, `header` returns the first match,
`headerAll` joins matches with `", "`.  Fields are `start`, `verb`, `uri`,
`code`, `reason`, `version`, `body` and `request`; a start line beginning
`SIP/2.0` makes a response, anything else a request.

```o9
m = new SipMessage();
print("parse ", m.parse(req), "\n");
print("method ", m.verb, " uri ", m.uri, " version ", m.version, "\n");
print("callid ", m.header("Call-ID"), "\n");
print("cseq ", m.header("cseq"), "\n");
print("body ", len(m.body), "\n");
```

### SipDigest

`parse(challenge)` fills `realm`, `nonce`, `qop`, `algorithm` and `opaque`
from the challenge value the caller passes (`WWW-Authenticate` or
`Proxy-Authenticate`).  `authorization(user, pass, verb, uri, nc, cnonce)`
returns the header value: HA1 is `MD5(user:realm:pass)`, HA2 is
`MD5(verb:uri)`, and a challenge that carries `qop` selects `auth` with
`nc` and `cnonce`; without `qop` it uses the legacy `MD5(HA1:nonce:HA2)`
form.

```o9
d = new SipDigest();
print("chal ", d.parse(
    "Digest realm=\"example.com\", nonce=\"dcd98b7102dd2f0e8b11d0f600bfb0c093\", qop=\"auth\", algorithm=MD5"),
    " realm ", d.realm, " qop ", d.qop, "\n");
auth = d.authorization("alice", "secret", "REGISTER",
    "sip:example.com", "00000001", "0a4f113b");
print("auth ", auth, "\n");
```

### SipTransport

`open(addr)` dials a Plan 9 address such as `udp!host!5060`; `local()` is
the bound endpoint and `host()` its address without the port.  Via and
Contact carry `local()`, and the SDP `c=` line uses `host()`.  `exchange(m)`
sends and reads: it repeats the send while nothing arrives, at most four
times, and once a reply arrives it reads past provisional (1xx) responses
until a final one.  A silent peer leaves an empty `SipMessage` with `code`
0.  `send`, `recv`, `setTimeout` and `close` expose the socket directly.

```o9
t = new SipTransport();
print("open ", t.open(addr), "\n");
print("local ", t.local(), "\n");
t.setTimeout(3000);
```

### SipRegister

`register(t, server, user, pass, expires)` sends `REGISTER sip:<server>`
with Via, From, To, Call-ID, CSeq, Contact, User-Agent, Allow and Expires,
then on 401 or 407 parses the challenge, increments CSeq and retries with
`Authorization` or `Proxy-Authorization`.  Fields `code`, `reason`,
`errmsg`, `callid`, `fromtag` and `cseq` report the exchange.

```o9
r = new SipRegister();
print("register ", r.register(t, server, user, pass, 300), "\n");
print("code ", r.code, " ", r.reason, "\n");
print("err ", r.errmsg, "\n");
```

### SipInvite

`invite(t, srv, usr, pass, dst, body)` builds the INVITE (`sip:<dst>@<srv>`)
with an `application/sdp` body.  On 401 or 407 it ACKs, builds the digest
for `INVITE`, and retries with a new branch and CSeq.  On a 2xx it parses
the answer with `SdpAnswer` first (a body with no audio section fails the
call), then sends the ACK and stores `remoteIp` and `remotePort`.  `bye(t)`
sends BYE with CSeq+1.  The ACK uses the INVITE's CSeq number.  Fields:
`code`, `reason`, `errmsg`, `callid`, `fromtag`, `totag`, `cseq`, `branch`,
`remoteIp`, `remotePort`, `server`, `user`, `local`, `dest`.

```o9
offer = new SdpOffer();
body = offer.audio(localIp, rtpPort);
inv = new SipInvite();
ok = inv.invite(t, server, user, pass, "9196", body);
print("invite ", ok, " ", inv.code, " ", inv.reason,
    " remote ", inv.remoteIp, "!", intstr(inv.remotePort), "\n");
```

```o9
print("bye ", inv.bye(t), " ", inv.code, " ", inv.reason, "\n");
```

### SdpOffer and SdpAnswer

`SdpOffer.audio(ip, port)` returns the body: `v=`, `o=`, `s=o9`,
`c=IN IP4 <ip>`, `t=`, `m=audio <port> RTP/AVP 0 8 101`, the three
`a=rtpmap` lines (PCMU, PCMA, telephone-event), `a=fmtp:101 0-15`,
`a=ptime:20` and `a=sendrecv`.  `SdpAnswer.parse(sdp)` returns true only
when it finds an `m=audio` with a positive port and a `c=IN IP4` line; it
fills `ip`, `port` and `payloads`.

```o9
offer = new SdpOffer();
body = offer.audio(localIp, rtpPort);
```

`SipInvite.invite` is the consumer: after the 2xx it parses `r.body`, and
the media path dials `inv.remoteIp` / `inv.remotePort`.  The call it makes
is the reference use of the answer class:

```o9
sdp = new SdpAnswer();
if(!sdp.parse(r.body)) {
    errmsg = "no audio in SDP answer";
    return false;
}
remoteIp = sdp.ip;
remotePort = sdp.port;
```

### RtpPacket

Fields `seq`, `ts`, `ssrc`, `pt`, `marker`, `payload`.  `build()` emits the
fixed 12-byte header (version 2, no padding, extension or CSRC), the marker
bit and 7-bit payload type, then the payload.  `parse(data)` rejects fewer
than 12 bytes or a version other than 2 and then fills the fields.

```o9
pkt = new RtpPacket();
pkt.ssrc = getpid();
pkt.pt = 0;
pkt.payload = tone.text();
```

```o9
pkt.seq = i;
pkt.ts = i * 160;
rtp.write(pkt.build());
```

### G711

`encode(pcm)` takes a signed 16-bit sample and returns the 8-bit mu-law
code; `decode(code)` returns the sample.  `encode` clamps magnitude at
32635 before the segment search.

```o9
g = new G711();
c = g.encode(0);
d = g.decode(c);
print("0 -> ", c, " -> ", d, "\n");
```

The call test fills one 20 ms frame with a 440 Hz square wave by encoding
`8000` and `-8000`:

```o9
tone.append(cast<byte>(g.encode(s)));
```

### AudioSink

`openTcp(addr)` dials a Plan 9 address (`tcp!host!port`); `writePcm(pcm)`
writes bytes and returns the count, or -1 if not open; `close()` closes.
The PCM is 16-bit little-endian samples with no rate information attached;
the caller keeps the 8 kHz G.711 rate.  There is no local `/dev/audio`
backend: the sink is a TCP endpoint on a host with speakers (the commit
notes use `pacat` behind `socat`).

```o9
sink = new AudioSink();
print("sink ", sink.openTcp(cat("tcp!", sinkAddr)),
    " pcm ", len(pcm.text()), "\n");
sink.writePcm(pcm.text());
sleep(1200);
sink.close();
```

## Tests

Four programs, all standalone `.o9` with a `main`.  None of them is listed
in `o9c/test/run_e2e.rc` and none has a `.expected` file, so `mk run-test`
does not run them; on 9front, build one the way `stdlibcase` does
(transpile the source path with `o9c` so imports resolve, compile and link
against `libo9.a`, run) and read the printed lines.

- `stdlib/e2e_sip.o9` — offline, no network: parses a REGISTER, round-trips
  it through `text()`, parses `sip:alice@example.com:5070;transport=udp`,
  and prints the digest challenge and authorization.
- `stdlib/e2e_g711.o9` — offline: mu-law round trips for 0, ±1000, ±8000
  and `decode(255)`.
- `stdlib/e2e_sip_register.o9` — live, manual.  Reads `/tmp/sip.conf` with
  `Config`: `server` (default `192.168.1.116`), `user` (default `1000`),
  `pass` (default empty), dials `udp!<server>!5060`, sets a 3000 ms
  timeout, and calls `register(..., 300)`.
- `stdlib/e2e_sip_call.o9` — live, manual.  Reads the same `server`, `user`
  and `pass`, plus `sink` (default `192.168.2.2!4000`).  It registers,
  offers `rtpPort = 30000 + (getpid() % 500) * 2`, invites `9196` (echo),
  binds a UDP socket, sends 50 PCMU frames at 20 ms, counts the echo
  through `/tmp/rtp.count`, decodes `/tmp/rtp.ulaw` to s16le, writes it to
  the sink, and BYEs.

The call test is also the reference for the media path: `new NetConn("udp")`
plus `bind(local, remote)` is the RTP socket.  UDP reads block (the comment in
the test says the UDP control has no timeout), so `rtp.tokenText()` goes to
`RtpCountRaw`, started with `spawn proc`, which loops on `NetReadRaw`,
appends each payload after the 12-byte header to `/tmp/rtp.ulaw` and counts
packets in `/tmp/rtp.count`.  The sender waits 500 ms after the last frame,
reads the count and closes the socket.

## Verified on dev9p

From the commits that landed the tests (`5ba267d`, `0d80078`), against
FreeSWITCH:

```text
register 1 200 OK
invite   1 200 OK remote 192.168.1.116!20018
rtp bind 1 local 192.168.2.202!30444
rtp sent 50 received 39
bye      1 200 OK
```

The later run with the PCM sink sent 50 frames, collected 29 echoes, wrote
9600 bytes of PCM and got BYE 200.

## Limits

- UDP only: there is no TCP or TLS transport, and both live tests dial
  `udp!`.  `sips:` is parsed and defaults to port 5061, but nothing is
  encrypted; there is no TLS or SRTP.
- One REGISTER challenge and one INVITE challenge: a second 401/407 fails
  the exchange.  Digest is MD5 only with `qop=auth` (no `auth-int`, no
  SHA-256, no `stale`/nonce re-try), the nonce count is always `00000001`,
  and challenge parsing stops after 32 fields.
- No CANCEL, PRACK, UPDATE, re-INVITE, OPTIONS handling or incoming calls:
  there is no UAS side, no listener and no in-dialog request other than ACK
  and BYE.  The `Allow` header advertises more methods than are implemented,
  and `Supported: 100rel, timer` is sent without PRACK or session timers.
- No ACK on the failure paths: a final INVITE answer that is neither 2xx nor
  a 401/407 digest challenge ends the call without one, and a 2xx whose SDP
  has no audio section fails before the ACK.  There are no transaction
  timers (A/B/F) and no retransmission schedule beyond `exchange`'s four
  sends.
- One dialog per object: `SipInvite` holds a single set of dialog fields.
  Call-ID, From tag and branch are derived from `getpid()` (the branch adds
  the CSeq), so two calls in one process would share them; CSeq starts at 1
  every time.
- No 3xx redirect handling and no proxy failover.  The server is dialed as
  `udp!host!5060`; there is no SRV/NAPTR lookup in this code.
- SDP is one audio stream, IPv4 only (`c=IN IP4`), and the offer lists
  PCMA and telephone-event that the code never uses; `SdpAnswer.payloads` is
  parsed but not consulted, and the caller sends PCMU whatever the answer
  says.  No hold, no re-offer, no codec selection.
- RTP is the fixed 12-byte header: no padding, extension, CSRC, RTCP or
  SRTP.  `parse` validates only the length and version, so a padded packet's
  payload includes the padding bytes.  There is no jitter buffer, no
  reordering, no duplicate or loss handling: the echoed payloads are
  appended in arrival order.
- G.711 is mu-law (PCMU, payload type 0) only.  The header comment mentions
  A-law but there is no A-law function.  Telephone-event (payload 101) is
  offered and never sent or received.
- `SipMessage.parse` returns true for any input; it does not validate the
  start line, required headers or `Content-Length`.

## History

```text
6e9c6ab sip: messages, URIs, MD5 digest and REGISTER over UDP
9ef4d3b sip: INVITE/ACK/BYE, SDP and RTP packet surface
5ba267d sip: working audio call to FreeSWITCH
0d80078 sip: audible audio through G.711 and a PCM sink
```
