# Streams over Ethernet and Wi-Fi

How a source chooses between the wired and the Wi-Fi stream of a device, and how Wi-Fi packets
enter the pipeline. The packets are described in
[`c64u-stream-spec.md`](../c64/c64u-stream-spec.md), the REST calls in
[`c64u-rest-api.md`](../c64/c64u-rest-api.md).

| File | Role |
|---|---|
| `src/network/c64-stream-link.{h,c}` | The choice: pure state, no OBS and no network |
| `src/network/c64-link-control.{h,c}` | Requests, status for the user, change of the link; runs on the retry worker |
| `src/network/c64-retry.{h,c}` | One attempt of the retry worker: the order of these steps |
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
- the wired start is accepted, but no picture arrives within 4 seconds after it while the device answers.

The 4 seconds count from the accepted start. A stream that stops is therefore started again on the same link
first, because the device may only have been restarted. When the stream list or a Wi-Fi start gets no answer, as with
a device that has the legacy control protocol but no REST API, the next start is wired again.

While Wi-Fi runs, the wired stream is tried beside it after 10 seconds, and again after each interval. The
stream changes over when 60 wired packets have arrived, and the Wi-Fi stream is stopped after that. A
wired stream that is lost within 60 seconds of a change doubles the interval, up to 320 seconds. Ethernet is
not tried while `GET /v1/streams` shows another receiver of a wired stream.

A device that does not answer at all is switched off or restarts. That does not change the link.

A refusal with another status is reported and does not lead to Wi-Fi. `401` and `403` have their own text,
because the user can correct the password.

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
ports of the new link, and a recording session goes on in the same folder.

A wired stream that runs causes no request and no timer. Its start takes four requests: the list, the picture, the sound
and the list. With Automatic, one question for the `unique_id` of the device follows.

### States and events

`active_link` is the state. The retry worker is the only thread that changes it. "Retry" is the retry of the
video processor thread after a second without a picture, or of the worker while nothing runs (every 1 to 5 seconds).

| State | Event | What happens | Next state |
|---|---|---|---|
| None | wired start accepted | receivers start | Ethernet |
| None | wired start refused (`500`, `503`, `404` with a list) | Automatic: Wi-Fi start in the same run, unless Wi-Fi was refused a moment ago | Wi-Fi or None |
| None | the list has never answered (`5xx`, timeout) | no start and no stop; status | None, retry |
| None | Wi-Fi start refused, or another receiver has it | status; Wi-Fi is asked again after 5 or 60 s. Automatic: Ethernet is next | None, retry |
| None, Ethernet, Wi-Fi | another receiver has the picture, the sound or the bus trace of the next link | no start. Automatic: the other link if it is free, else the status names both receivers | the free link, or None, retry |
| Ethernet, Wi-Fi | the list after the start shows another receiver of the picture | status; the source stops only what is still its own | None, retry |
| Ethernet, Wi-Fi | the list after the start names an unknown format | sound: silence and status. Picture: status, the stream is stopped | the same, or None, retry |
| None | a start gets no answer | it counts as this source's stream and is stopped; Automatic: Ethernet is next | None, retry |
| any | nothing answers at the address in use | status "does not answer"; a known other address is used once it is confirmed; Automatic: [search](#search) | None or the same, retry |
| Ethernet | the picture stops | retry on Ethernet; refused: as in None | Ethernet or Wi-Fi |
| Ethernet | no picture for 4 s after an accepted start, the device answers | Automatic: Wi-Fi start; the wired stream is stopped after it | Wi-Fi, or Ethernet when Wi-Fi refuses |
| Wi-Fi | the picture stops | retry over Wi-Fi; refused: status, Automatic: Ethernet is next | Wi-Fi or Ethernet |
| Wi-Fi | no picture for 4 s after an accepted start, the device answers | Automatic: wired start; the Wi-Fi stream is stopped after it | Ethernet, or Wi-Fi when Ethernet refuses |
| Wi-Fi | the try of Ethernet is due (10 to 320 s) | Automatic: wired start beside Wi-Fi; 60 packets within 1 s: change, otherwise stop it and plan the next try | Ethernet or Wi-Fi |
| Wi-Fi | the sound is refused or gets no answer | the picture goes on; the sound is asked for again after 5, 10, 20 ... 320 s, not when another receiver has it | Wi-Fi |
| Ethernet, Wi-Fi | the picture arrives, but the status or the next link says otherwise | after 5 s status and next link follow the running stream, and tries of Ethernet are planned again | the same |
| any | the stop of an unused stream is not confirmed | again after 2, 4, 8, 16 and 32 s, then given up with a log line | the same |
| any | **Take Over Stream** | one start that may replace the receiver that is shown | the link of that stream, or as after a refusal |
| any | setting changed | Automatic keeps the running link and tries Ethernet at once; otherwise start over the chosen link | the chosen link |
| any | another device selected | start over; the previous device is stopped by the queue in `c64-device-switch.c` | None |
| any | source closed | no further start; the streams of this source are stopped | end |

Everything above that waits for a time is in one place: `c64_link_plan_check` runs at the end of every run of
the worker and sets `link_check_at_ns` to the earliest of these times, at least one second ahead. The
processor thread reads only this value, so the link never causes more than one run a second.

### Streams that this source has started

`wifi_started` and `ethernet_started` are set before the request, because a start whose answer is lost may
run. They are cleared when the device refuses the start, confirms the stop, or shows a list without a stream to
this source. Before a stop, the list shows whether the stream still goes to this source, and only then it is
stopped. A start without an answer can be carried out later: the list is read again 2 seconds after it. With firmware
that has no list, the wired streams are stopped without asking.

When a source is closed, the worker sends no further start, and the end of the source stops its streams. OBS
waits for the request in progress (at most 1.5 s, or 3 s for the stop of a Wi-Fi stream) and then at most 1 s for each
request: release of the keys, then the list or the two wired stops. After an unanswered list, no stop is sent. A device
that accepts connections but does not answer therefore delays the end of a source by about 5 seconds at most. When a start without an answer was less than 2 seconds
ago, or a stop was refused, the list is read once more, which adds at most 4 seconds.
Previous devices that still wait for their stop add their own requests. A device discovery that runs for the source
stops probing, so it holds the source for less than 2 seconds.

## The other address of the device

When the configured address stops answering, the control requests go to another known address of the same
device: the one its Wi-Fi packets came from, or one that discovery, a search or the sender verification found. With
**Ethernet**, only the configured address is used.

An address can belong to another device by now. `c64_link_is_our_device` therefore compares the hardware
`unique_id` at that address with the one of the selected device, each time before the address is used. The
question carries no password. A device with a password refuses `GET /v1/info` without it, and one whose web service
is off does not answer. Both are then asked through the ident service (`json` to UDP port 64), which tells the
`unique_id` to everybody. Nothing else goes to an
address that is not confirmed: no password, stream start, key or script. The same check protects the change of the
configured address when no wired picture arrives, the sender verification, and the stop of a previous device.

The `unique_id` of the device comes from its configured address: from the question after a wired start, from the first
Wi-Fi start, or from the profile that discovery has made of that address.

### Search

With **Automatic**, a device that has streamed and then stops answering at every known address is searched in the
local networks by its `unique_id` (`c64_device_find_address`). The first search starts at once, the next ones 10, 20,
40 ... 320 s after the one before. There are at most ten until a stream starts again. A search runs on its own thread for up to
12 seconds and ends early when the source is closed or gets another host. It only asks for the
`unique_id`, without the password. The address it finds is kept in the source as one more known address. The
search does not change the settings, the list of devices or the selected device.

Discovery also finds the other address and stores it with the device. It runs at the start of OBS and on **Find
Devices**. Neither starts a stream to find an address. A Wi-Fi stream that runs anyway also tells its address in the stream list (`source_ip`).

The other address stays unknown, and the stream cannot go on without the cable, when

- the device is not connected to Wi-Fi;
- its Wi-Fi address is in a network that the search does not cover;
- it does not tell a `unique_id`: the setting **Unique ID** is empty, or it has a password and its ident service is off.

The status then says that the device does not answer, and that its Wi-Fi address can be entered as host.

### Packets from another address

A device that was entered by its Wi-Fi address sends the wired stream from its wired address. The packets are dropped
until the sender is known to be the device. Two decisions are separate:

- **Receiving.** The sender is accepted when it tells the same `unique_id`. When one of the two addresses does not tell it,
  `c64_sender_stops_with_device` stops the stream at the configured device and starts it again. The sender is
  accepted when its packets end with the stop. This happens once for each unknown sender, and for the same one at most every 30
  seconds while no picture arrives. It sends nothing to the sender. Only firmware without the stream list needs it: a device
  with the list names the sender, so there is no such stop.
- **Requests** go to that address only when it tells the same `unique_id`.

## Which packets are played

The packets of the wired sound have no mark, and data of the Wi-Fi sound played as samples is noise at full volume.
A Wi-Fi packet never has the 770 bytes of a wired one: a packet that would is sent with one more byte of 0. These rules
apply, so that a cut or late packet is not played either:

- **Port.** Each link has its own ports. Ethernet uses the configured ones, and Wi-Fi those 10 above
  (`c64_wifi_port_step`; 20 above when the configured ports are 10 apart, below them at the end of the range). At a
  change of the link the old sockets are closed. A late packet of the other link therefore reaches no socket, also when
  both interfaces of the device have the same address. When a former port of one link becomes a port of the other one, its
  sound is silent for 5 seconds after the change.
- **Sender** (`c64-sound-sender.h`). After each start, `GET /v1/streams` has to show the entry of this source: stream,
  interface and receiver. Only its `source_ip` is heard. Until the list has answered, or without such an entry, the sound is
  silent.
- **Format.** `encoding` of that entry has to be `pcm` or `rice` for the sound and `raw` or `context` for the picture.
  Otherwise nothing is played, and the status says so.
- **Length and content** can only refuse a packet. Wired sound has exactly 770 bytes. A Wi-Fi packet has another length and
  has to decode to its last byte, with all samples within 16 bits.

Three cases have no entry in the list:

- Firmware without the list has no Wi-Fi streams. Every sender that belongs to the device is a wired one.
- A device that refuses the REST connection can only be asked over the legacy protocol. Its packets of 770 bytes are played when the sender has never
  sent another length and eight packets in a row have consecutive numbers.
- A source with the host `0.0.0.0` only receives and has one port for both links. The same rule applies to it. A Wi-Fi picture
  shows that its sender uses Wi-Fi; from then on its sound is read as Wi-Fi sound only.

A gateway or a container can change the sender. When the list has an entry of this source, but the sound comes from another
address, it stays silent, and after 5 seconds the status names this cause.

Only a `404` or a refused connection to the REST port means older firmware. A list that has answered once and then answers
`404` counts as a fault.

### The last check before the output

All sound leaves the plugin through `c64_audio_output`, for OBS and for `audio.wav`. A receiver that has recognised and
decoded a packet completely adds a seal over all its bytes (`c64-audio-guard.h`). `c64_process_audio_packet` plays silence for
a packet without a valid seal, for example from a slot of the network buffer that was read late, and for data that has the
statistics of coded data. Packets that are repeated, late or out of a new sequence do not reach it. Queued sound, the history for filling gaps and
the timeline are cleared at every start.

A filled gap is never louder than the sound that it was made from: each side stays within its peak of the last 20 ms. It is
made only from sound that was played. A gap is silent after 40 ms, so sound from before a long gap fills no later one. When a packet is dropped behind the receiver, the history starts again.

### The previous device at another address

Discovery or the user can replace the host by another address of the same device. The queue of previous devices
then holds the device in use. `c64_keep_current_device` compares host, address of the Wi-Fi stream and `unique_id` of
each entry with those of the source, and drops such an entry without a stop. The streams of the entry are the
source's own again; one that is not in use is stopped like any other.

## Streams of other receivers

The device sends each stream to one receiver over Ethernet and to one over Wi-Fi, and a start replaces the receiver.
The source never does that by itself. It reads `GET /v1/streams` directly before every start, wired ones
included, and once after it, because the two requests are not one step.

- An earlier run of this source that was killed can have left a stream of the other link at the ports of the next start. It is
  ended first, and the list is read again. This needs its destination to be an address of this computer with ports that the source
  has bound, so no other program can be its receiver. A stream to any other address or port is left alone.
- The ports of the next stream are bound before its start. When another program has them, the running stream goes on.
- A link is in use when its picture or sound goes to another address or port than those of this source. A bus trace over
  Ethernet counts too, because a wired picture ends it.
- Automatic uses Ethernet when it is free, else Wi-Fi when it is free. When both are in use nothing is started, and the status
  names both receivers. With **Ethernet** or **Wi-Fi**, the status says when the other link is free.
- **Take Over Stream** is the only way to replace a receiver. The permission is for the receiver that is shown and
  for one attempt. A change of the device, the connection or the receiver ends it. When both links are in use, it
  takes the Ethernet stream.
- An entry with the address and port of this source is its own stream, for example from before a crash of OBS. It is used again.
- A multicast group that the source is set to receive is used without a start when the device already sends to it. Any other group
  counts as another receiver.
- Only streams that go to this source are stopped.

A stream that another receiver has taken from this source is not taken back. Nothing is started or stopped while the answer to the list is a `5xx`, a timeout or any other
error and the firmware is not known to have no list. The status says so when the list has never answered, and the
source asks again.

Firmware that answers `404` to the list, or refuses the REST connection, does not tell who has a stream. A start replaces the receiver there, and all streams are stopped before it.

The device ends the running stream before it starts the new one. When a take-over is refused and the list shows
that the other receiver has lost its stream, the status says so.

## Packets

The receive threads decode Wi-Fi packets and store the result in the FIFOs in wired format: 68 video packets for a PAL picture, 60 for NTSC,
and two audio packets for each block of 8 ms. The network buffer, timestamps, effects, recording and CSV logs
therefore have one path for both links. The rows of `network.csv` are packets in wired format, and lost
Wi-Fi packets are counted in the log line `CONNECTION: Wi-Fi lost ...`.

Every length, line count and index of a packet is checked before it is used. A picture is shown when all its
packets have arrived; otherwise the previous picture stays. Lines that the device could not store keep their
old content.

A packet does not say whether the C64 runs in PAL or NTSC. A picture of more than 240 lines means PAL until
the stream starts again.

### Start and restart of a stream

Wi-Fi packets carry no time, and the device sends the first picture and the first block about 100 ms ahead of
the running stream. `src/network/c64-wifi-start.h` therefore watches each stream for at least 350 ms, until
half a second after the first packet of either stream. The packet with the shortest delay places the stream on
the shared timeline, and the number of each later packet gives its time. The watched packets are not played or
recorded, so picture and sound of a recording begin together.

A lost sound block is filled when the next one arrives, and a pause of the network delays both streams. The mixer of OBS has
played silence for that time by then, unless the times that it gets are ahead of the clock. Picture and sound over Wi-Fi
therefore get times 70 ms ahead (`C64_WIFI_RESERVE_NS`), beside the **Buffer Delay**, which is 10 ms by default. This adds 80 ms to the
delay of the Wi-Fi stream. Longer pauses are still heard. Wired streams have no such reserve.

A stream that starts again while the source goes on is watched in the same way. The start shows in a number
that does not fit the time since the packet before it, or in the packet of two bytes with which the device
opens every sound stream. The other stream is then watched too, so both are placed by the same clock. The gap in
a recording is filled. When only the picture is missing, the plugin does not start the sound again.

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
- `tests/network/test_c64_wifi_start.c`: picture and sound meet whatever the delay of the first packets is,
  also after a restart; a gap or a late packet is no restart.
- `tests/network/test_c64_stream_link.c`: every change of the choice, on a simulated clock.
- `tests/network/test_c64_link_control.c`: the attempts of the retry worker (`c64-retry.c`) and their requests against a fake device: refusals, old firmware,
  another receiver, take-over and its failure, restarts, missing answers, the identity of another address, the search,
  repeated stops, closing after any request. On a simulated clock: the number of requests after every kind of
  refusal and in pseudo-random sequences of events, and the recovery after them.
- `tests/network/test_c64_device_scan_hermetic.c`: the `unique_id` is read without the password.
- `tests/libobs/`: the built plugin in libobs with fake devices on the loopback network: unsaved settings during 50 s
  of a wired stream, **Find Devices** during a Wi-Fi stream, the search, a device with a password
  that was entered by its Wi-Fi address, late packets of the other link with two addresses and with one, other receivers on each link
  with each setting, and lost and late sound at the output of the mixer. These tests need root for ports 80 and 64, and Xvfb; CTest skips them otherwise.
- `tests/libobs/test_audio_safety.c`: the receiver, the processor thread and the output functions with the two functions
  of libobs replaced. A quiet tone runs through changes of the link and the device, together with damaged, mixed and
  random packets. No sample may be louder than the tone.
- `tests/network/test_c64_link_properties.c`: visibility, defaults and saved values in the properties.
- `tests/script/fuzz/fuzz_wifi_stream.c`: both decoders and the parser of the stream list.
- `tests/e2e/scenarios/ntsc_wifi`, `pal_wifi_mono_loss` and `ntsc_link_change`: OBS with a mock device that
  streams over Wi-Fi, loses packets, and has its cable pulled and plugged in again. In the last one the wired address
  stops answering, and the stream goes on at the address that discovery has found.
