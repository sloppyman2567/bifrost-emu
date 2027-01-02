package org.bifrost.stress;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTimestamp;
import android.media.AudioTrack;
import android.media.MediaPlayer;
import android.media.PlaybackParams;
import android.media.SoundPool;
import java.io.File;
import java.io.FileOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;

/** What plays: tracks, short effects and the player. All of it is almost silent. */
final class Sounds {
    private static final float QUIET = 0.001f;
    private static final int[] RATES = {8000, 22050, 44100, 48000};

    private static AudioAttributes game() { return new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_GAME).build(); }

    static short[] tone(int frames, int channels, int rate, double pitch) {
        short[] pcm = new short[frames * channels];
        for (int i = 0; i < pcm.length; i++) pcm[i] = (short) (8000 * Math.sin(2 * Math.PI * pitch * (i / channels) / rate));
        return pcm;
    }

    interface Done { boolean yes() throws Exception; }
    static boolean within(long ms, Done done) throws Exception {
        for (long end = System.nanoTime() + ms * 1_000_000; !done.yes(); Thread.sleep(5)) if (System.nanoTime() > end) return done.yes();
        return true;
    }

    /** One AudioTrack, streamed or played from its own buffer, whose position says how much of it has been played. */
    static final class Track implements Parts.Part {
        private final boolean fixed;
        private AudioTrack track;
        private int rate, channels, size;
        private int state;  // AudioTrack.PLAYSTATE_*
        private long written;  // streamed: frames since the position was 0. Fixed: where the position ends when it plays to its end
        private long left;  // frames from before a stop, which may still be played and counted after it
        private long seen;

        Track(boolean fixed) { this.fixed = fixed; }

        @Override public String toString() { return fixed ? "fixed track" : "streamed track"; }

        private String open(Random random) throws Exception {
            rate = RATES[random.nextInt(RATES.length)];
            channels = 1 + random.nextInt(2);
            int mask = channels == 1 ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
            int frames = fixed ? 100 + random.nextInt(rate / 8) : AudioTrack.getMinBufferSize(rate, mask, AudioFormat.ENCODING_PCM_16BIT) / 2 / channels * (1 + random.nextInt(3));
            track = new AudioTrack.Builder().setAudioAttributes(game())
                    .setAudioFormat(new AudioFormat.Builder().setSampleRate(rate).setChannelMask(mask).setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                    .setTransferMode(fixed ? AudioTrack.MODE_STATIC : AudioTrack.MODE_STREAM).setBufferSizeInBytes(frames * 2 * channels).build();
            track.setVolume(QUIET);
            size = track.getBufferSizeInFrames();
            if (fixed) Parts.same("written", frames * channels, track.write(tone(frames, channels, rate, 440), 0, frames * channels));
            else track.setStartThresholdInFrames(1);  // else nothing plays before the buffer is full
            Parts.same("state", AudioTrack.STATE_INITIALIZED, track.getState());
            state = AudioTrack.PLAYSTATE_STOPPED;
            written = fixed ? size : 0;
            left = seen = 0;
            return "open " + rate + " Hz, " + channels + " channels, " + size + " frames";
        }

        private int position() { return track.getPlaybackHeadPosition(); }

        /** Waits until all of it has been played. */
        private void settle() throws Exception {
            boolean there = within(4000 + written * 2000 / rate, () -> position() >= written);
            Thread.sleep(40);
            int now = position();
            if (!there || now > written + left) throw new Parts.Wrong("Android: played " + written + (left > 0 ? " to " + (written + left) : "") + "\nhere:    played " + now);
            seen = now;
            left = now - written;
            written = now;
        }

        @Override public String step(Random random) throws Exception {
            if (track == null) return open(random);
            int kind = random.nextInt(20);
            if (kind == 0) { close(); return "release"; }
            if (kind < 6) {
                if (fixed && state == AudioTrack.PLAYSTATE_STOPPED) {  // from the start, perhaps with a loop
                    int count = random.nextInt(3), from = random.nextInt(size - 50), to = from + 20 + random.nextInt(size - from - 20);
                    if (count > 0) Parts.same("loop", AudioTrack.SUCCESS, track.setLoopPoints(from, to, count));
                    written = size + (long) count * (to - from);
                    track.play();
                    state = AudioTrack.PLAYSTATE_PLAYING;
                    return "play with " + count + " loops of " + from + " to " + to;
                }
                track.play();
                state = AudioTrack.PLAYSTATE_PLAYING;
                return "play";
            }
            if (kind < 8) {
                track.pause();
                if (state == AudioTrack.PLAYSTATE_PLAYING) state = AudioTrack.PLAYSTATE_PAUSED;
                else if (state == AudioTrack.PLAYSTATE_STOPPED) state = track.getPlayState();
                return "pause";
            }
            if (kind < 10) {
                left = fixed ? 0 : written + left - (state == AudioTrack.PLAYSTATE_STOPPED ? 0 : Math.min(position(), written));
                track.stop();
                state = AudioTrack.PLAYSTATE_STOPPED;
                written = fixed ? size : 0;
                seen = 0;
                Parts.same("position after stop", 0, position());
                return "stop";
            }
            if (kind < 12 && state == AudioTrack.PLAYSTATE_PLAYING) { settle(); return "wait for " + written; }
            if (kind == 12) { track.setVolume(random.nextBoolean() ? 0 : QUIET); return "volume"; }
            if (kind == 13) {
                int speed = rate / 2 + random.nextInt(rate);
                Parts.same("rate", AudioTrack.SUCCESS, track.setPlaybackRate(speed));
                Parts.same("rate", speed, track.getPlaybackRate());
                return "rate " + speed;
            }
            if (fixed) return null;
            if (kind == 14 && state != AudioTrack.PLAYSTATE_PLAYING) {
                track.flush();
                written = left = seen = 0;
                Parts.same("position after flush", 0, position());
                return "flush";
            }
            int frames = 1 + random.nextInt(rate / 10);
            short[] pcm = tone(frames, channels, rate, 440);
            boolean playing = state == AudioTrack.PLAYSTATE_PLAYING, wait = random.nextBoolean();
            long most = playing ? frames : Math.min(frames, size - Math.max(0, written - seen - 1)), before = written;
            int took = track.write(pcm, 0, pcm.length, wait ? AudioTrack.WRITE_BLOCKING : AudioTrack.WRITE_NON_BLOCKING);
            if (took < 0 || took % channels != 0) throw new Parts.Wrong("Android: a write of whole frames\nhere:    write gave " + took);
            took /= channels;
            written += took;
            if (playing && wait) Parts.same("frames of a write that waits", frames, took);
            if (took > frames || !playing && before == 0 && left == 0 && took != Math.min(frames, size))
                throw new Parts.Wrong("Android: took " + most + " of " + frames + "\nhere:    took " + took);
            return (wait ? "write " : "offer ") + frames + ", took " + took;
        }

        @Override public void check() throws Exception {
            if (track == null) return;
            Parts.same("play state", state, track.getPlayState());
            int now = position();
            if (now < seen || now > written + left) throw new Parts.Wrong("Android: position " + seen + " to " + (written + left) + "\nhere:    position " + now);
            seen = now;
            AudioTimestamp time = new AudioTimestamp();
            if (!fixed && state == AudioTrack.PLAYSTATE_PLAYING && track.getTimestamp(time) && time.nanoTime > System.nanoTime() + 1_000_000_000L)
                throw new Parts.Wrong("Android: a time stamp of now\nhere:    " + (time.nanoTime - System.nanoTime()) / 1000000 + " ms ahead");
        }

        @Override public void close() {
            if (track != null) track.release();
            track = null;
        }
    }

    static File wav(File file, int rate, int ms) throws Exception {
        short[] pcm = tone(rate * ms / 1000, 1, rate, 440);
        ByteBuffer data = ByteBuffer.allocate(44 + pcm.length * 2).order(ByteOrder.LITTLE_ENDIAN);
        data.put("RIFF".getBytes()).putInt(36 + pcm.length * 2).put("WAVEfmt ".getBytes()).putInt(16).putShort((short) 1).putShort((short) 1)
                .putInt(rate).putInt(rate * 2).putShort((short) 2).putShort((short) 16).put("data".getBytes()).putInt(pcm.length * 2);
        for (short each : pcm) data.putShort(each);
        try (FileOutputStream out = new FileOutputStream(file)) { out.write(data.array()); }
        return file;
    }

    /** Short effects, as games play them. */
    static final class Effects implements Parts.Part {
        private final File folder;
        private SoundPool pool;
        private int streams, files;
        private final List<Integer> loaded = new ArrayList<>(), playing = new ArrayList<>();
        private final List<Integer> ready = new ArrayList<>();

        Effects(File folder) { this.folder = folder; }

        @Override public String toString() { return "effects"; }

        @Override public String step(Random random) throws Exception {
            if (pool == null) {
                pool = new SoundPool.Builder().setMaxStreams(streams = 1 + random.nextInt(6)).setAudioAttributes(game()).build();
                pool.setOnLoadCompleteListener((from, id, status) -> { synchronized (ready) { ready.add(status == 0 ? id : -id); } });
                return "open for " + streams;
            }
            int kind = random.nextInt(12);
            if (kind == 0) { close(); return "release"; }
            if (kind < 3 || loaded.isEmpty()) {
                int ms = 10 + random.nextInt(400), id = pool.load(wav(new File(folder, "effect" + files++ % 8 + ".wav"), RATES[random.nextInt(RATES.length)], ms).getPath(), 1);
                if (id == 0 || loaded.contains(id)) throw new Parts.Wrong("Android: a new sound\nhere:    sound " + id);
                if (!within(8000, () -> { synchronized (ready) { return ready.contains(id) || ready.contains(-id); } })) throw new Parts.Wrong("Android: sound " + id + " loads\nhere:    no answer");
                synchronized (ready) { if (ready.contains(-id)) throw new Parts.Wrong("Android: sound " + id + " loads\nhere:    an error"); }
                loaded.add(id);
                return "load " + id + " of " + ms + " ms";
            }
            int id = loaded.get(random.nextInt(loaded.size()));
            if (kind < 8) {
                int stream = pool.play(id, QUIET, QUIET, 1, random.nextInt(4) == 0 ? random.nextInt(3) : 0, 0.5f + random.nextFloat() * 1.5f);
                if (stream == 0 || playing.contains(stream)) throw new Parts.Wrong("Android: a new stream\nhere:    stream " + stream);
                playing.add(stream);
                return "play " + id + " as " + stream;
            }
            if (kind == 8) {
                loaded.remove((Integer) id);
                Parts.same("unload", true, pool.unload(id));
                Parts.same("unload again", false, pool.unload(id));
                Parts.same("play what is gone", 0, pool.play(id, QUIET, QUIET, 1, 0, 1));
                return "unload " + id;
            }
            if (kind == 9) { pool.autoPause(); return "pause all"; }
            if (kind == 10) { pool.autoResume(); return "resume all"; }
            if (playing.isEmpty()) return null;
            int stream = playing.get(random.nextInt(playing.size()));
            switch (random.nextInt(4)) {
                case 0: pool.stop(stream); return "stop " + stream;
                case 1: pool.pause(stream); return "pause " + stream;
                case 2: pool.resume(stream); return "resume " + stream;
                default: pool.setRate(stream, 0.5f + random.nextFloat()); return "rate of " + stream;
            }
        }

        @Override public void check() { }

        @Override public void close() {
            if (pool != null) pool.release();
            pool = null;
            loaded.clear();
            playing.clear();
            synchronized (ready) { ready.clear(); }
        }
    }

    /** MediaPlayer with a sound file. */
    static final class Player implements Parts.Part {
        private final File file;
        private MediaPlayer player;
        private int length;
        private boolean playing, loops;
        private final AtomicInteger ends = new AtomicInteger(), errors = new AtomicInteger();

        Player(File folder) { file = new File(folder, "player.wav"); }

        @Override public String toString() { return "player"; }

        @Override public String step(Random random) throws Exception {
            if (player == null) {
                length = 200 + random.nextInt(1200);
                wav(file, RATES[random.nextInt(RATES.length)], length);
                player = new MediaPlayer();
                ends.set(0);
                player.setOnCompletionListener(each -> ends.incrementAndGet());
                player.setOnErrorListener((each, what, extra) -> { errors.incrementAndGet(); return true; });
                player.setAudioAttributes(game());
                player.setDataSource(file.getPath());
                player.setVolume(QUIET, QUIET);
                if (random.nextBoolean()) player.prepare();
                else {
                    CountDownLatch ready = new CountDownLatch(1);
                    player.setOnPreparedListener(each -> ready.countDown());
                    player.prepareAsync();
                    if (!ready.await(8, TimeUnit.SECONDS)) throw new Parts.Wrong("Android: prepared\nhere:    no answer");
                }
                playing = loops = false;
                if (Math.abs(player.getDuration() - length) > 2) Parts.same("duration", length, player.getDuration());
                return "open " + length + " ms";
            }
            switch (random.nextInt(9)) {
                case 0: close(); return "release";
                case 1: case 2:
                    player.start();
                    playing = true;
                    return "start";
                case 3:
                    if (!playing) return null;
                    player.pause();
                    playing = false;
                    Parts.same("playing", false, player.isPlaying());
                    return "pause";
                case 4: {
                    int to = random.nextInt(length);
                    if (playing) { player.pause(); playing = false; }
                    CountDownLatch there = new CountDownLatch(1);
                    player.setOnSeekCompleteListener(each -> there.countDown());
                    player.seekTo(to, MediaPlayer.SEEK_CLOSEST);
                    if (!there.await(8, TimeUnit.SECONDS)) throw new Parts.Wrong("Android: at " + to + "\nhere:    no answer");
                    int now = player.getCurrentPosition();
                    if (Math.abs(now - to) > 60) Parts.same("position", to, now);
                    return "seek to " + to;
                }
                case 5: loops = !loops; player.setLooping(loops); Parts.same("loops", loops, player.isLooping()); return "loops " + loops;
                case 6:
                    if (!playing) return null;
                    float speed = 0.5f + random.nextInt(4) * 0.5f;
                    player.setPlaybackParams(new PlaybackParams().setSpeed(speed));
                    return "speed " + speed;
                default: {  // to the end, which a looping one has none of
                    if (loops) { player.setLooping(false); loops = false; }
                    int before = ends.get();  // the end of an earlier start may still be told: then it plays on
                    player.start();
                    if (!within(8000 + length * 3, () -> ends.get() > before && !player.isPlaying() || errors.get() > 0)) throw new Parts.Wrong("Android: ends\nhere:    still at " + player.getCurrentPosition() + " of " + length);
                    playing = false;
                    Parts.same("playing at the end", false, player.isPlaying());
                    return "play to the end";
                }
            }
        }

        @Override public void check() throws Exception {
            Parts.same("errors", 0, errors.get());
            if (player == null) return;
            int now = player.getCurrentPosition();
            if (now < 0 || now > length + 100) throw new Parts.Wrong("Android: position 0 to " + length + "\nhere:    position " + now);
        }

        @Override public void close() {
            if (player != null) player.release();
            player = null;
            errors.set(0);
        }
    }
}
