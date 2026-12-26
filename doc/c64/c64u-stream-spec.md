# C64 Ultimate Data Stream Specification

Source: https://1541u-documentation.readthedocs.io/en/latest/data_streams.html#data_streams

## Overview

The C64 Ultimate provides three primary real-time data streams over its built-in Ethernet interface. Firmware with the
`start_wifi` calls in its REST API also sends the video and audio streams over Wi-Fi, in the formats
[Video over Wi-Fi](#video-over-wi-fi) and [Audio over Wi-Fi](#audio-over-wi-fi):

1. VIC Video Stream (ID 0)
2. Audio Stream (ID 1)
3. Debug Stream (ID 2)

All streams are intended for debugging, regression testing, cycle-accurate analysis, and lossless digital capture of video and audio output directly from the hardware, without analog conversion.

## Network Protocol

- **Transport:** UDP (connectionless)
- **Delivery Model:** Best effort, no guaranteed delivery, no retransmission
- **Latency Characteristics:** Minimal, determined by packetization and network stack
- **Control Channel:** TCP socket `64` on the C64 Ultimate for stream control commands

### Addressing Modes

The C64 Ultimate supports three transmission modes, selected implicitly by the destination IP address:

| Mode      | Address Type                | Notes                                         |
| --------- | --------------------------- | --------------------------------------------- |
| Unicast   | Single host IPv4 address    | Recommended when IGMP snooping is unavailable |
| Multicast | 224.0.0.0 – 239.255.255.255 | Requires receiver to join multicast group     |
| Broadcast | Network broadcast address   | Not recommended on shared networks            |

### Multicast Operation Details

- Multicast operation relies on IGMP for group membership management.
- IGMP snooping capable switches selectively forward multicast traffic only to interested ports.
- Without IGMP snooping, multicast traffic is treated as broadcast and floods the LAN.
- IGMP switching is based solely on IP address. UDP port numbers are not considered.
- To receive multiple streams via multicast, distinct multicast IP addresses must be used.

### Practical Recommendation

- Unicast is recommended on home or mixed wired/Wi-Fi networks.
- Multicast is suitable on controlled wired LANs with IGMP snooping enabled.
- Broadcast should be avoided due to unnecessary network load.

## Video Stream (ID 0)

### Stream Purpose

The VIC Video Stream represents the active VIC-II video output window, digitally sampled and transmitted in real time.

The stream does not represent the full physical video output resolution. Instead, it transmits a precisely defined cropped window aligned to reference images used by the VICE test suite.

### Stream Format

- **Packet Size:** 780 bytes
  - Header: 12 bytes
  - Payload: 768 bytes
- **Color Depth:** 4-bit VIC color indices
- **Encoding:** Uncompressed (encoding type = 0)

### Resolution and Cropping Behavior

| Video Mode | Physical Output Resolution | Streamed Resolution |
| ---------- | -------------------------- | ------------------- |
| PAL        | 400 × 288                  | 384 × 272           |
| NTSC       | 400 × 240                  | 384 × 240           |

Cropping details:

- Horizontal cropping: 8 pixels removed from each side (400 → 384)
- Vertical cropping (PAL): 8 lines removed top and bottom (288 → 272)
- Vertical cropping (NTSC): no vertical cropping


### Frame Structure

- **Lines per packet:** 4
- **Packets per frame:**
  - PAL: 272 ÷ 4 = 68 packets
  - NTSC: 240 ÷ 4 = 60 packets

Each packet contains four consecutive raster lines.

### Packet Header (12 bytes)

| Offset | Field            | Description                                      |
| ------ | ---------------- | ------------------------------------------------ |
| 0–1    | Sequence number  | 16-bit LE, increments per packet                 |
| 2–3    | Frame number     | 16-bit LE                                        |
| 4–5    | Line number      | 16-bit LE, bit 15 indicates last packet of frame |
| 6–7    | Pixels per line  | Always 384                                       |
| 8      | Lines per packet | Always 4                                         |
| 9      | Bits per pixel   | Always 4                                         |
| 10–11  | Reserved (packet type indicator) | `0000` for video                    |

### Pixel Data

- **Format:** 4-bit VIC color indices
- **Byte Order:** Little-endian, low nibble first
- **Payload Layout:**
  4 lines × 384 pixels = 1536 pixels = 768 bytes

### VIC Color Mapping (4-bit)

The following RGB colors are only indicative examples. The actual RGB color mapping depends on the configured .vpl VICE palette file.

| Code | Color Name  | RGB Hex |
| ---- | ----------- | ------- |
| 0    | Black       | #000000 |
| 1    | White       | #FFFFFF |
| 2    | Red         | #9F4E44 |
| 3    | Cyan        | #6ABFC6 |
| 4    | Purple      | #A057A3 |
| 5    | Green       | #5CAB5E |
| 6    | Blue        | #50459B |
| 7    | Yellow      | #C9D487 |
| 8    | Orange      | #A1683C |
| 9    | Brown       | #6D5412 |
| 10   | Light Red   | #CB7E75 |
| 11   | Dark Grey   | #626262 |
| 12   | Mid Grey    | #898989 |
| 13   | Light Green | #9AE29B |
| 14   | Light Blue  | #887ECB |
| 15   | Light Grey  | #ADADAD |

### Runtime Palette Packet

> Experimental: needs firmware that sends palette information in the video stream.

Supporting firmware can send the active 16-color RGB palette on the video UDP
port. The client must opt in by starting video through REST with `palette=1`;
ordinary and legacy stream starts remain unchanged.

The 60-byte packet deliberately resembles a video packet so receivers that did
not opt in degrade gracefully. It is software-generated and does not consume a
video sequence number. Offset 10–11 is the sole normative packet-type
discriminator; clients must also require the exact datagram size before parsing.

| Offset | Reused video-header field | Value or meaning                                      |
| ------ | ------------------------- | ----------------------------------------------------- |
| 0–1    | Sequence number           | Palette generation, 16-bit LE                         |
| 2–3    | Frame number              | Always 0                                              |
| 4–5    | Line number               | 239                                                    |
| 6–7    | Pixels per line           | 384                                                    |
| 8      | Lines per packet          | 1                                                      |
| 9      | Bits per pixel            | 4                                                      |
| 10–11  | Reserved (packet type indicator) | `0001` for a palette packet                    |
| 12–59  | Payload                   | 16 triples in VIC index order: `red`, `green`, `blue` |

Line 239 is deliberately a valid, high raster line. A legacy receiver that
ignores the packet-type indicator may briefly write the short payload there,
then later real video packets overwrite it before the frame completes. One line
of 384 four-bit pixels limits that accidental update to the smallest video
packet geometry without disturbing PAL/NTSC detection. The declared geometry
would imply a 192-byte payload, while only 48 bytes follow; every receiver must
bound reads and copies by the UDP datagram length.

Firmware sends the current palette immediately after an opted-in start, repeats
it once per second so a lost UDP packet repairs itself, and coalesces rapid
changes to at most one packet per 20 ms. Generation comparison uses 16-bit
serial arithmetic so wrap from 65535 to 0 is newer. A receiver must reset its
generation baseline whenever the stream restarts because firmware generation
starts over after a device reboot and is not monotonic across boots.
The c64stream renderer snapshots one complete lookup table per assembled frame,
so a received update takes effect on a whole-frame boundary and cannot mix two
palettes within one output frame.

Palette packets leave through the same interface as the FPGA VIC stream and
from its source port 53248, for unicast and multicast alike, so they arrive from
the same address and port as the video. On an Ultimate that answers on both
Ethernet and Wi-Fi, that is the Ethernet address; receivers must accept only
the configured device address or another address verified by device discovery.

### Authentic C64 Display Border Dimensions

Inner screen size is identical for PAL and NTSC: **320 × 200 pixels**

| Mode | Borders (L R T B) | Streamed Resolution |
| ---- | ----------------- | ------------------- |
| NTSC | 32 32 20 20       | 384 × 240           |
| PAL  | 32 32 35 37       | 384 × 272           |

Horizontal borders are symmetric. Vertical borders differ due to PAL timing.

### Video over Wi-Fi

Every pixel arrives exactly, coded with a context coder. The 12-byte header has the fields of a wired packet, with these
differences:

| Offset | Field | Over Wi-Fi |
| ------ | ----- | ---------- |
| 0-1 | Packet number | starts at 0 with every start of the stream, and when the C64 changes between PAL and NTSC |
| 4-5 | Bit 15: last packet of the picture. Bits 0-14: | number of the packet within the picture, from 0 |
| 8 | Lines | half the number of lines of the picture: 136 for PAL, 120 for NTSC. Valid in the last packet only |
| 10-11 | Encoding | 2 |
| from 12 | Code | 1,440 bytes, or less in the last packet |

A picture is coded as one piece and cut into packets of 1,440 bytes of code. Only the last one may be shorter. The code
of packet `n` of a picture starts at byte 1,440 * `n` of the code, so a picture is complete when the packets 0 to the
last one have arrived. A picture of random pixels takes about 54,000 bytes.

Byte 8 of the last packet gives the number of lines of the picture: 2 * byte 8. The device may fail to store all lines
of a picture in time. In PAL, byte 8 is then below 136, and in NTSC below 120. It can be 0, and such a picture repeats
the frame number of the one before. A receiver keeps the old content of the lines that are missing.

A packet does not say whether the C64 runs in PAL or NTSC. A picture of 240 lines is either a complete NTSC picture or a
PAL picture that ended early. A receiver that has seen a picture of more than 240 lines since the last start of the
stream can take it as PAL.

The code always describes 272 lines. Lines that the picture does not have are colour 0. In NTSC, a receiver shows the
first 240.

When a packet is missing, the lines decoded from the bytes before the gap are right: a line is right when the decoder
took no byte from after the gap up to the end of that line. The rest of that picture is lost. A receiver can show those
lines or keep the previous picture. The next picture is not affected, because nothing is carried from one picture to
the next.

#### The picture code

Pixels are decoded from left to right, lines from top to bottom. Each pixel is four bits, the highest first.

**Neighbours.** `W`, `N`, `NW` and `NE` are the colours to the left, above, above left and above right of the pixel.
A neighbour outside the picture is 0.

**Tables.** There are two tables of 4,096 entries. An entry holds a number `p` from 1 to 511: the share, of 512, that the
next bit is 1. In every picture all entries start at 256. An entry that holds 256 counts as unused, also when it got
back to 256 later.

**Addresses.** `rot(c, k)` rotates 12 bits to the left: `((c << k) | (c >> (12 - k))) & 4095`. With
`a = W | N << 4 | NW << 8` and `b = W | N << 4 | NE << 8`, the addresses of a bit are

    first table:   a ^ rot(a, 1) ^ rot(a, 9)  ^ node
    second table:  b ^ rot(b, 3) ^ rot(b, 11) ^ node

`node` is 1 followed by the bits of this pixel that are already decoded: 1 for the highest bit, up to 15 for the lowest.

**Start value.** When an entry that is read holds 256, a start value takes its place, for coding and for moving. For bit
number `s` (3 for the highest, 0 for the lowest), the colour `N` *agrees* when its bits above bit `s` equal the bits
decoded so far: `(16 | N) >> (s + 1) == node`. The same applies to `W`.

| Condition, the first one that holds | Start value |
| --- | --- |
| `N` and `W` agree, and their bit `s` differs | 300 when the bit of `N` is 1, otherwise 212 |
| `N` agrees | 480 when the bit of `N` is 1, otherwise 32 |
| `W` agrees | 480 when the bit of `W` is 1, otherwise 32 |
| none | 256 |

**Coding and moving.** The bit is coded with `(p + q) >> 1`, where `p` and `q` are the values of the two entries. Then
each entry moves towards the bit, by one eighth of the distance and at least 1, and stays within 1 to 511:

    after a 1:  p = min(511, p + max(1, (511 - p) >> 3))
    after a 0:  p = max(1, p - max(1, p >> 3))

#### The arithmetic coder

The coder is binary, with a range of 24 bits, and reads and writes whole bytes. In both directions a 1 takes the lower
part of the range.

**Decoder.** At the start of a picture, `range` is `0xFFFFFF` and `value` is the first three bytes of the code, the first
byte highest. One bit with the share `percent` is decoded like this:

    bound = (range >> 9) * percent
    if value < bound:
        bit = 1; range = bound
    else:
        bit = 0; value = value - bound; range = range - bound
    while range < 0x10000:
        value = value << 8 | next byte of the code
        range = range << 8

A byte past the end of the code of a complete picture is 0. `value` stays below `range`, so both fit in 24 bits.

**Encoder.** A receiver does not need it. It explains the bytes. The encoder keeps the lower end of the range in `low`
and holds back bytes that a carry can still change: one byte `cache`, followed by `pending` bytes of value 255.

    start:  low = 0, range = 0xFFFFFF, no cache, pending = 0

    encode one bit:
        bound = (range >> 9) * percent
        if bit == 1:  range = bound
        else:         low = low + bound; range = range - bound
        while range < 0x10000:
            shift(); range = range << 8

    shift():
        if low < 0xFF0000 or low >= 0x1000000:
            carry = low >> 24
            write (cache + carry) & 255, if there is a cache
            write (255 + carry) & 255, pending times; pending = 0
            cache = (low >> 16) & 255
        else:
            pending = pending + 1
        low = (low & 0xFFFF) << 8

    end of a picture:  shift() four times

The four last calls of `shift()` write what is left of `low`.

#### Decoder of a picture

This Python function returns the colour numbers of a whole code, one byte per pixel.

```python
def decode_picture(code):
    def rot(c, k):
        return ((c << k) | (c >> (12 - k))) & 4095

    first, second = [256] * 4096, [256] * 4096
    code = bytes(code)
    value = int.from_bytes((code + bytes(3))[:3], "big")
    at, span = 3, 0xFFFFFF
    picture = bytearray(384 * 272)

    def colour(x, y):
        return picture[y * 384 + x] if 0 <= x < 384 and y >= 0 else 0

    for y in range(272):
        for x in range(384):
            w, n = colour(x - 1, y), colour(x, y - 1)
            a = w | n << 4 | colour(x - 1, y - 1) << 8
            b = w | n << 4 | colour(x + 1, y - 1) << 8
            a ^= rot(a, 1) ^ rot(a, 9)
            b ^= rot(b, 3) ^ rot(b, 11)
            node = 1
            for s in (3, 2, 1, 0):
                start = 256
                n_agrees = (16 | n) >> (s + 1) == node
                w_agrees = (16 | w) >> (s + 1) == node
                n_bit, w_bit = n >> s & 1, w >> s & 1
                if n_agrees and w_agrees and n_bit != w_bit:
                    start = 300 if n_bit else 212
                elif n_agrees:
                    start = 480 if n_bit else 32
                elif w_agrees:
                    start = 480 if w_bit else 32
                p, q = first[a ^ node], second[b ^ node]
                p = start if p == 256 else p
                q = start if q == 256 else q

                bound = (span >> 9) * ((p + q) >> 1)
                if value < bound:
                    bit, span = 1, bound
                    p = min(511, p + max(1, (511 - p) >> 3))
                    q = min(511, q + max(1, (511 - q) >> 3))
                else:
                    bit, value, span = 0, value - bound, span - bound
                    p = max(1, p - max(1, p >> 3))
                    q = max(1, q - max(1, q >> 3))
                while span < 0x10000:
                    value = value << 8 | (code[at] if at < len(code) else 0)
                    at, span = at + 1, span << 8

                first[a ^ node], second[b ^ node] = p, q
                node = node << 1 | bit
            picture[y * 384 + x] = node & 15
    return bytes(picture)
```

## Audio Stream (ID 1)

### Stream Purpose

The audio stream is sourced after the internal audio mixer and represents the exact digital audio signal delivered to HDMI and the analog audio codec.

### Stream Format

- **Packet Size:** 770 bytes
  - Header: 2 bytes
  - Payload: 768 bytes
- **Samples per Packet:** 192 stereo samples
- **Sample Format:** 16-bit signed, little-endian
- **Channel Order:** Left, Right interleaved

### Exact Sample Rates

Derived directly from hardware clock frequencies:

| Mode | Exact Frequency     | Deviation from 48 kHz |
| ---- | ------------------- | --------------------- |
| PAL  | 47982.8869047619 Hz | −356.52 ppm           |
| NTSC | 47940.3408482143 Hz | −1242.9 ppm           |

Rounded values (47983 / 47940 Hz) are for display only.

### Packet Structure

| Offset | Field           |
| ------ | --------------- |
| 0–1    | Sequence number |
| 2–769  | Audio samples   |

### Audio over Wi-Fi

16-bit samples packed without loss, in mono or stereo, at 48 or 24 kHz.

A block is 8 ms of sound: 384 pairs of samples at 48 kHz, or 192 at 24 kHz. A block is one packet. A block that is too
long for one packet is two packets. Every packet can be decoded alone. No packet is longer than 1,440 bytes.

| Bytes | Field |
| --- | --- |
| 0-1 | Block number, up by one for every block, wrapping after 65535. Both packets of a divided block have the same number. |
| 2 | Bits 4-7: sound format, 0 for the format described here. Bit 0: straight line prediction for channel 0. Bit 1: the same for channel 1. Bit 2: mono, only channel 0 is sent. Bit 3: 24 kHz, otherwise 48 kHz. With bit 2 set, bit 1 is 0. |
| 3 | Half the number of the first pair of the block in this packet: 0, or in the second packet of a divided block the place where it goes on |
| from 4 | Bits, the lowest bit of each byte first. Unused bits of the last byte are 0. |

**Unknown format.** A receiver must check bits 4-7 of byte 2 first. When they are not 0, it drops the packet, plays
silence for that block and reports an unknown sound format. Of such a packet, only bytes 0-1 and bits 4-7 of byte 2 have
a known meaning. The values 1 to 15 are reserved for other formats.

**Mono and stereo.** A receiver keeps the audio output open in stereo all the time and reads bit 2 of every packet. When
it is set, it plays channel 0 on both sides. It never opens or configures the output again because this bit changed,
which can happen with every block. No fade is needed.

| | Channel 0 | Channel 1 |
| --- | --- | --- |
| Stereo | left | right minus left |
| Mono | (left + right) / 2, rounded down | not sent |

So in stereo, right is channel 0 plus channel 1.

At 48 kHz, stereo samples are equal to those of the Ethernet stream. At 24 kHz, the device filters and halves the rate
before it packs the samples. With `channel_mode=auto`, a block is mono while left and right are practically the same.

#### The sound code

A packet holds pair after pair, and for each pair the value of channel 0 and then, in stereo, that of channel 1. Each
channel keeps its own value before `v1`, difference before `d1` and `mean`. At the start of every packet, `v1` and `d1`
are 0 and `mean` is 1,024.

One value is read as follows.

1. `k` is the number of bits of `mean >> 4`: 0 for 0, 1 for 1, 2 for 2 and 3, and so on.
2. Count bits of 1 up to the first 0, at most 8. This is `q`.
3. When `q` is below 8, a 0 has ended the count. Read `k` more bits, the lowest first, as `r`. Then `u = (q << k) | r`.
4. When `q` is 8, no 0 follows. Read 20 bits, the lowest first: they are `u`.
5. The error is `e = u / 2` for an even `u` and `e = -(u + 1) / 2` for an odd one.
6. The difference is `d = e`. With straight line prediction for this channel, it is `d = e + d1`, except for the first
   two values of the channel in a packet, where `d = e`.
7. The value is `v = v1 + d`. Then `v1 = v`, `d1 = d` and `mean = mean + u - (mean >> 3)`.

**Where a packet ends.** A block of 8 ms can take more bytes than fit in one packet. So a packet ends after the last
pair of the block, and also after an even number of pairs when it has at least 1,424 complete bytes, header included,
that is when at least 11,392 bits are used. The block then goes on in a second packet, which starts like every packet.
A receiver applies the same rule, so the packet has no field for the number of pairs. Byte 3 of the second
packet is half the number of pairs of the first. A block is never divided in mono or at 24 kHz.

#### Decoder of a sound packet

This Python function returns the number of the first pair, the pairs as `(left, right)` and whether the packet is mono.

```python
def decode_sound(packet):
    flags = packet[2]
    assert flags >> 4 == 0, "unknown sound format"
    mono = bool(flags & 4)
    size = 192 if flags & 8 else 384
    first = 2 * packet[3]
    at = 32                                   # position in bits, after the header

    def bit():
        nonlocal at
        value = packet[at >> 3] >> (at & 7) & 1
        at += 1
        return value

    def bits(count):
        return sum(bit() << i for i in range(count))

    v1, d1, mean = [0, 0], [0, 0], [1024, 1024]
    pairs = []
    for i in range(size - first):
        values = [0, 0]
        for c in range(1 if mono else 2):
            k = (mean[c] >> 4).bit_length()
            q = 0
            while q < 8 and bit():
                q += 1
            u = (q << k) | bits(k) if q < 8 else bits(20)
            e = -(u >> 1) - 1 if u & 1 else u >> 1
            d = e + d1[c] if flags >> c & 1 and i >= 2 else e
            values[c] = v1[c] + d
            v1[c], d1[c] = values[c], d
            mean[c] += u - (mean[c] >> 3)
        left = values[0]
        pairs.append((left, left) if mono else (left, left + values[1]))
        if i % 2 == 1 and at >> 3 >= 1424:
            break
    return first, pairs, mono
```

#### Lost sound

A receiver compares the block number of a packet with the newest one it has seen: `d = (number - newest) mod 65536`.

| `d` | The packet is |
| --- | --- |
| 0 | the second packet of a divided block, or a repeated packet |
| 1 to 250 | of the next block, or of a later one after a gap of up to 249 blocks, almost 2 seconds |
| 65520 to 65535 | late, at most 16 blocks behind. Drop it. |
| anything else | of a stream that has started again, or that was away for longer. Fill nothing, and go on from this block. |

For a gap, the block number and byte 3, with the end of the packet before, say exactly which pairs are missing. A
receiver never shortens the gap, so sound and picture stay together. It should fill the gap like this:

1. Take the last 20 ms before the gap, left plus right. Find the distance from 2 to 80 ms at which the sound before it
   is most similar, that is with the largest normalised correlation.
2. Repeat the sound of that distance, for left and right alike, and fade it to silence over 40 ms.
3. Blend over 2 ms into the sound after the gap.

A simple receiver may play silence instead, with a fade of about 1 ms on both sides so that it does not click.

The sample rates follow the clock of the C64 and differ slightly from the nominal values. A receiver that plays for a
long time has to adapt to the rate at which the packets arrive.

## Debug Stream (ID 2)

The debug stream exists over Ethernet only.

### Overview

Firmware requirement: version 3.7 or higher (Ultimate firmware ≥ 1.28).

The Debug Stream provides cycle-accurate tracing of internal bus activity for advanced diagnostics, emulator validation, and hardware-level timing analysis.

### Supported Debug Sources

- 6510 CPU
- VIC-II
- 1541 Drive CPU

Supported combinations:

- 6510 only
- VIC only
- 6510 & VIC
- 1541 only
- 6510 & 1541

### Bandwidth Constraints

- Each debug configuration consumes approximately 32 Mbps.
- Due to the 100 Mbps Ethernet limit:
  - Debug Stream cannot be used simultaneously with the Video Stream.
  - Not all debug combinations can be enabled together.

### Packet Structure

- **Payload size:** 1444 bytes
- **Entries per packet:** 360
- **Entry size:** 32 bits
- **Header:**
  - 16-bit sequence number
  - 16-bit reserved field

### Debug Entry Formats

#### 6510 / VIC

| Bit    | Signal  |
| ------ | ------- |
| 31     | PHI2    |
| 30     | GAME#   |
| 29     | EXROM#  |
| 28     | BA      |
| 27     | IRQ#    |
| 26     | ROM#    |
| 25     | NMI#    |
| 24     | R/W#    |
| 23..16 | Data    |
| 15..0  | Address |

#### 1541

| Bit    | Signal     |
| ------ | ---------- |
| 31     | 0          |
| 30     | ATN        |
| 29     | DATA       |
| 28     | CLOCK      |
| 27     | SYNC       |
| 26     | BYTE_READY |
| 25     | IRQ#       |
| 24     | R/W#       |
| 23..16 | Data       |
| 15..0  | Address    |

### Tooling

- `grab_debug.py` for capture
- `dump_bus_trace.c` for VCD conversion
- Compatible with GTKWave and similar viewers

## Control Commands

### Command Interface

- **Transport:** TCP
- **Port:** 64

### Commands

| Action         | Command |
| -------------- | ------- |
| Enable stream  | FF2n    |
| Disable stream | FF3n    |

Where `n` is the stream ID.

---

### Parameters

1. Duration in 5 ms ticks (0 = infinite)
2. Destination string (optional)

---

### Examples

```
Enable stream 0 for 1 second:
20 FF 02 00 00 C8

Enable stream 0 indefinitely to 192.168.0.119:
20 FF 0F 00 00 00 192.168.0.119

Disable stream 0:
30 FF 00 00
```
