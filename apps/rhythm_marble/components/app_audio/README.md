# app_audio

Owns the speaker path end to end: codec open, a PCM ring, a built-in 120 BPM
synthesizer, the block-to-DMA feeder and a 512-point FFT that publishes 48 bands.
No audio assets and no network are involved; an A2DP or file producer can replace
the synth without touching the visual half.

Public API: `app_audio_start()`, `app_audio_spectrum()`, `app_audio_status()`.
`app_audio_spectrum()` matches `app_rhythm_spectrum_fn`, so `main` passes it
straight into `app_rhythm_create()`.

## Format and memory

48 kHz, 16-bit, stereo. The PCM ring is 192 KB in PSRAM (`xStreamBufferCreateWithCaps`);
only the staging block handed to `esp_codec_dev_write()` is internal RAM, because
I2S DMA cannot read PSRAM. If the PSRAM allocation fails the ring falls back to
32 KB internally and the prefill drops to 16 KB — a prefill larger than the ring
would keep the output muted forever.

The ring uses a whole-block trigger (`AUDIO_BLOCK_BYTES`), so every receive returns
a 16-bit-aligned block and a short read cannot leave the stream on an odd byte
offset.

## Sampling point

`app_audio_fft_push()` is called from `feed_task` immediately before the DMA write.
Sampling at the synth or decoder exit looks ahead by however much the ring holds
(up to ~2 s here) and the visuals stop matching what the listener hears.

## Tasks

| Task | Prio | Core | Role |
| --- | --- | --- | --- |
| `audio.synth` | 3 | 0 | Fills the ring; blocks when the ring is full, never drops samples |
| `audio.feed` | 7 | 0 | Pops a block, pushes it to the FFT queue, writes it to the codec |
| `audio.spec` | 4 | 1 | Consumes 512-sample windows and publishes bands at 15 ms intervals |

Audio work sits on core 0 and the FFT on core 1 so spectrum analysis never delays
the DMA feed. `audio.feed` needs 6 KB of stack: it holds 1 KB of mono plus 2 KB of
interleaved stereo staging before the codec call chain.

## Failure and freshness

- The codec opens at volume 0 and is unmuted only after the prefill threshold, so
  the first stall is not an audible pop.
- Output level is `AUDIO_VOLUME` (30 on the codec's 0..100 scale) and is set once
  when the ring is up, with no ramp. The synth is a debug source, and 45 was loud
  enough on the device speaker to be the first thing the field says; 30 keeps the
  music under the ball.
- `app_audio_start()` logs and returns an error instead of aborting; the field then
  runs silent because `app_audio_fft_read()` reports stale data.
- The FFT queue drops backlog instead of replaying it, and bands older than
  `FFT_STALE_US` (250 ms) report `false`, which makes the model relax.
- `app_audio_status()` exposes block, underrun and window counters for diagnostics.
