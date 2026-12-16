# Host audio and API forwarding

- AudioThunk's shared state and callback coordination live in
  `AudioThunk/AudioThunkInternal.hpp`. Keep each API backend with its dispatch
  stage and maintain one shared callback reentrancy guard across translation units.
- Android startup must initialize AudioThunk and wire its guest runner. Managed
  AAudio callbacks run on the Bionic adapter's own pthread, preserving Bionic TLS;
  the host pump skips streams claimed by that guest thread. Bounded callback
  waits must allow group exit to complete.
- Only the dedicated Linux SDL worker can opt into FrostJIT dispatch. It uses
  the callback return sentinel on its own guest CPU and restores its dispatch
  state. Never give this path to inline calls that borrow an active guest CPU.
  Keep the stream marked active through completion or cancellation; a
  cancelled or incomplete callback must not queue its PCM. `linux_audio`
  checks callback buffer size, lock and pause in both engines.
- The mixer output is always 48 kHz stereo float (`Audio::kOutputRate`): no guest stream may choose or change it (the
  first stream used to, and a mono 8 kHz sound then silenced the right side of everything after it). Each push converts
  to stereo (`StereoDownmix.hpp`, Android's `ChannelMix.h` gains) and then to 48 kHz (`StreamResampler.hpp`, windowed
  sinc, state kept across writes, output length exact). The default channel order is Android's by count; ALSA streams pass
  `alsa_speakers`, SDL devices `sdl_speakers`, AAudio a positional channel mask. PulseAudio streams take the default
  order, which differs from PulseAudio's own default map above two channels.
- Stream counts and `stream_buffer_info` are in the caller's input frames, from the counters, never converted from the
  ring fill (SDL's queued size must equal what was queued). `stream_buffer_info` holds a few frames of capacity back so
  that a write of the space it offers always fits.
- `stream_delay` is the ring plus a model of the host buffer (a callback's frames play after the period already playing);
  SDL2 shows nothing of the sound server's latency. `stream_drain` waits for it and gives up on a stream that stops
  advancing. ALSA `snd_pcm_drain`/`snd_pcm_delay`/close and `pa_simple_drain`/`pa_simple_get_latency` use them. Never
  hold the thunk's `mu` across a drain or a blocking write: delay queries from another thread would queue behind it.
- With no host device (SDL could not open one, or a headless build) `Audio` drains unpaused streams at the output rate, like
  a silent device (`drain_without_device_locked_`), so writers neither hang nor run unpaced. A device takes over
  through the mixer; both credit frames with `consume_frames_locked_`. `audio_test` covers it on a host without sound.
- `AAudioStream_write` follows AOSP's legacy `AudioStreamTrack::write`: a positive timeout blocks until every frame is written
  (2 s budget, `pump_mu` released while waiting), zero never waits, and a stopped or paused stream returns what fit. SDL's AAudio
  backend writes with a 1 ms timeout and discards a short count, so a bounded wait would drop audio.
- A stream joining or leaving the mix fades over 3 ms (`StreamDeclick.hpp`, `make test-audio-declick`), and a data-callback
  AAudio stream restarted after a stop drops its old queued audio. Pause keeps it, and write-mode streams may prefill while stopped.
- `AudioThunk/AudioThunk.cpp` owns export registration; the Android adapter builder
  reads its AAudio export list. Keep that tooling in sync when moving registration.
  AAudio validation, defaults and state rules follow AOSP libaaudio
  `android-15.0.0_r1`, and its exports match that release's
  `src/libaaudio.map.txt`; strings returned to the guest live in guest memory.
  A buffer capacity request sizes the stream ring (`Audio::stream_open`
  `min_frames`) rather than failing: FMOD fails its output init on a refusal.
  `BIFROST_AUDIO_TRACE` (a `DebugFlags.hpp` switch) traces audio thunk calls, and `BIFROST_AUDIO_DUMP` (`1` keeps the PCM for
  `--audio-dump`'s WAV at exit; an absolute path writes it raw as it arrives, for a managed app that a signal ends) dumps it.
- Native `AudioTrack` clients (Java AudioTrack, SoundPool, MediaPlayer) play through
  `Guest/Android/Adapters/audio_track.c`, the server side of AudioFlinger's
  control-block protocol (`createTrack` in `FrameworkAudioTracks`): one AAudio
  data-callback stream per track on the managed libaaudio adapter. Keep the
  cblk layout, obtain/release/flush/stop rules and futex wakes matched to
  AOSP `AudioTrackShared` `android-15.0.0_r1` (static tracks: `StaticAudioTrackServerProxy`
  and `SingleStateQueue`; never touch `u.streaming` of a static track, the union holds its
  queues); its `_Static_assert`s pin the offsets and `ManagedServiceBatch.audioTracks` and
  `staticAudioTracks` check real clients. The host stream keeps the track's creation rate;
  a later `mSampleRate` is resampled in the server. `createTrack` refuses
  a nested request on its own thread: with Android's `libaaudio` in place of the adapter the
  stream open loops back into it (`ManagedServiceBatch` mode `no-audio-adapter` covers this).
- Managed OpenSL ES is the guest `Guest/Android/Adapters/opensles.c`, layered on
  the managed libaaudio adapter (its callback thread runs buffer-queue callbacks),
  not the host `AudioThunk/OpenSL.cpp` vtables. Keep its result codes and
  validation matched to AOSP wilhelm `android-15.0.0_r1`, and its exports to
  that release's `libOpenSLES.map.txt`.
- Native thunk return polarity must preserve the SVC dispatch convention:
  a handled host return is not permission to run a second syscall dispatcher.
- Managed `isMusicActive` reflects real started host output streams. Keep audio
  service answers tied to supported state rather than unconditional success.
- Validate host callback stress/frame counters and the managed Bionic AAudio
  thread and OpenSL ES player tests in JIT/interpreter. Host tests alone
  do not validate Android TLS. `make test-audio-frame-counters` covers the mixer (output format, conversion,
  delay and drain) and `test_linux_audio` the ALSA and Pulse drain and delay arms. `SDL_AUDIODRIVER=disk` captures
  what the host device would play.
