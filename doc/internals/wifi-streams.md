# Streams over Ethernet and Wi-Fi

How a source chooses between the wired and the Wi-Fi stream of a device, and how Wi-Fi packets
enter the pipeline. The packets are described in
[`c64u-stream-spec.md`](../c64/c64u-stream-spec.md), the REST calls in
[`c64u-rest-api.md`](../c64/c64u-rest-api.md).

| File | Role |
|---|---|
| `src/network/c64-stream-link.{h,c}` | The choice: pure state, no OBS and no network |
| `src/network/c64-link-control.{h,c}` | Requests, status for the user, change of the link; runs on the retry worker |
| `src/network/c64-wifi-video.{h,c}` | Decodes Wi-Fi pictures and hands them on as wired packets |
| `src/audio/c64-wifi-audio.{h,c}` | Decodes Wi-Fi sound, fills lost sound, hands it on as wired packets |
| `src/ui/c64-link-properties.{h,c}` | Connection, status, Wi-Fi options and take-over in the properties |

## Choice of the link

The answer of a device to `PUT /v1/streams/video:start` says whether Ethernet works: the device sends
over its wired port only, and refuses when the port has no link, no address or no way to the receiver.
`GET /v1/info` says nothing about it, because it answers on every interface.

**Automatic** starts the wired stream. Wi-Fi is next when one of these is true:

- the device answers `503` or `500`;
- it answers `404` and also answers `GET /v1/streams`, so it has the call and did not find this
  computer. Firmware without the list has no Wi-Fi streams either, and its `404` leads to the legacy
  control protocol;
- the wired start is accepted, but no picture arrives for 4 seconds while the device answers.

While Wi-Fi runs, the wired stream is tried beside it after 10 seconds, and again after each interval. The
stream changes over when 60 wired packets have arrived, and the Wi-Fi stream is stopped after that. A
wired stream that is lost within 60 seconds of a change doubles the interval, up to 320 seconds. Ethernet is
not tried while `GET /v1/streams` shows another receiver of the wired picture, because a start replaces it.

A device that does not answer at all is switched off or restarts. That does not change the link.

A refusal with another status, such as `403`, is reported and does not lead to Wi-Fi.

**Ethernet** never sends a Wi-Fi request. **Wi-Fi** sends no wired start. A Wi-Fi start is repeated at most
every 60 seconds when the firmware, the FPGA image or the transport cannot do it, and every 5 seconds
after another refusal.

```mermaid
stateDiagram-v2
  [*] --> Ethernet: wired start accepted
  [*] --> WiFi: wired start refused
  Ethernet --> WiFi: refused, or no picture for 4 s while the device answers
  WiFi --> Ethernet: 60 wired packets arrived beside the Wi-Fi stream
  WiFi --> Ethernet: no picture for 4 s while the device answers
```

A change of the link takes the path of a device switch (see
[`device-switch.md`](device-switch.md#device-transition-srcc64-sourcec)): the receivers start again on the
same ports, and a recording session goes on in the same folder.

When the configured address stops answering, the control requests go to another known address of the same
device: the one its Wi-Fi packets came from, or one that discovery or the sender verification found. A
device that is only known by the address of its unplugged wired port cannot be reached this way.

## One receiver over Wi-Fi

The device sends each Wi-Fi stream to one receiver, and a start replaces the receiver. Before the first
start, and before a repeated one, `GET /v1/streams` shows who has the stream. Another receiver is left
alone: the status names its address, and **Take Over Wi-Fi Stream** is the only way to replace it. A stream
that another receiver has taken from this source is not taken back, and is not stopped when the source stops.

## Packets

The receive threads store Wi-Fi packets in the same FIFOs as wired ones. The processor thread decodes them
and passes the result to the wired path in wired format: 68 video packets for a PAL picture, 60 for NTSC,
and two audio packets for each block of 8 ms. The network buffer, timestamps, effects, recording and CSV logs
therefore have one path for both links. The rows of `network.csv` are packets in wired format, and lost
Wi-Fi packets are counted in the log line `CONNECTION: Wi-Fi lost ...`.

Every length, line count and index of a packet is checked before it is used. A picture is shown when all its
packets have arrived; otherwise the previous picture stays. Lines that the device could not store keep their
old content.

A packet does not say whether the C64 runs in PAL or NTSC. A picture of more than 240 lines means PAL until
the stream starts again.

### Start of a stream

Wi-Fi packets carry no time, and the device sends the first picture and the first block about 100 ms ahead of
the running stream. `src/network/c64-wifi-start.h` therefore watches each stream for at least 250 ms, until
half a second after the first packet of either stream. The packet with the shortest delay places the stream on
the shared timeline, and the number of each later packet gives its time. The watched packets are not played or
recorded, so picture and sound of a recording begin together.

### Lost sound

Blocks are sorted by the rules under [Lost sound](../c64/c64u-stream-spec.md#lost-sound). A gap is filled by
repeating the sound of the distance (2 to 80 ms) at which the last 20 ms are most similar, the same for left and
right. The filling fades to silence over 40 ms and is blended over 2 ms into the next sound. The gap keeps its
length. OBS, the recorder and the analysis receive the filled sound.

Lost sound of the wired stream is concealed separately in `src/audio/c64-audio-timeline.c`, by holding the
last sample with a fade.

## Status

`c64_link_status_text` gives the text of **Connection in use**. The OBS log has the same information on
lines that start with `CONNECTION:`, each written once per change.

## Tests

- `tests/network/test_c64_wifi_video.c`, `test_c64_wifi_audio.c`: decoders with the vectors of the format
  document and with cut, damaged, repeated and restarted streams; the length and the edges of filled gaps.
- `tests/network/test_c64_wifi_start.c`: picture and sound meet whatever the delay of the first packets is.
- `tests/network/test_c64_stream_link.c`: every change of the choice, on a simulated clock.
- `tests/network/test_c64_link_control.c`: the requests against a fake device: refusals, old firmware,
  another receiver, take-over, trying Ethernet, no flood of requests.
- `tests/network/test_c64_link_properties.c`: visibility, defaults and saved values in the properties.
- `tests/script/fuzz/fuzz_wifi_stream.c`: both decoders and the parser of the stream list.
- `tests/e2e/scenarios/ntsc_wifi`, `pal_wifi_mono_loss` and `ntsc_link_change`: OBS with a mock device that
  streams over Wi-Fi, loses packets, and has its cable pulled and plugged in again.
