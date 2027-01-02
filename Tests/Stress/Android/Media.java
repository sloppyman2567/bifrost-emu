package org.bifrost.stress;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.ImageFormat;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.media.MediaMuxer;
import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Random;

/** What an app plays and records without a microphone: Sounds, and sound and videos it encodes itself and then reads back. */
final class Media {
    static List<Parts.Part> all(Context app) throws Exception {
        File folder = new File(app.getCacheDir(), "media");
        Tree.delete(folder);
        folder.mkdirs();
        return Arrays.asList(new Sounds.Track(false), new Sounds.Track(true), new Sounds.Effects(folder), new Sounds.Player(folder),
                new Recording(), new Video(folder, 0), new Video(folder, 1));
    }

    private static final class Sample {
        final byte[] data;
        final long time;
        final int flags;
        Sample(byte[] data, long time, int flags) { this.data = data; this.time = time; this.flags = flags; }
    }
    private interface Feed { /** Fills an input buffer and queues it. False after the last. */ boolean next(MediaCodec codec, int index) throws Exception; }
    private interface Take { void next(MediaCodec codec, int index, MediaCodec.BufferInfo info) throws Exception; }

    /** Runs a codec from its first input to the end of its output. Returns the format of its output. */
    private static MediaFormat run(MediaCodec codec, Feed feed, Take take) throws Exception {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        MediaFormat format = null;
        boolean more = true;
        for (long last = System.nanoTime(); ; ) {
            if (more) {
                int in = codec.dequeueInputBuffer(2000);
                if (in >= 0) { more = feed.next(codec, in); last = System.nanoTime(); }
            }
            int out = codec.dequeueOutputBuffer(info, 2000);
            if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) format = codec.getOutputFormat();
            if (out >= 0) {
                last = System.nanoTime();
                boolean end = (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0;
                take.next(codec, out, info);
                if (end) return format;
            }
            if (System.nanoTime() - last > 15_000_000_000L) throw new Parts.Wrong("Android: " + codec.getName() + " goes on\nhere:    nothing for 15 seconds");
        }
    }

    private static Feed samples(List<Sample> samples, int from, int to) {
        int[] at = {from};
        return (codec, index) -> {
            if (at[0] >= to) { codec.queueInputBuffer(index, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM); return false; }
            Sample sample = samples.get(at[0]++);
            codec.getInputBuffer(index).put(sample.data);
            codec.queueInputBuffer(index, 0, sample.data.length, sample.time, 0);
            return true;
        };
    }

    private static Take into(List<Sample> samples) {
        return (codec, index, info) -> {
            byte[] data = new byte[info.size];
            ByteBuffer buffer = codec.getOutputBuffer(index);
            buffer.position(info.offset);
            buffer.get(data);
            if (info.size > 0 && (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) samples.add(new Sample(data, info.presentationTimeUs, info.flags));
            codec.releaseOutputBuffer(index, false);
        };
    }

    /** Stops a decoder in the middle, as an app does that seeks: what comes afterwards has to be right all the same. */
    private static void disturb(MediaCodec codec, List<Sample> samples, int count) throws Exception {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        for (int i = 0; i < count && i < samples.size(); i++) {
            int in = codec.dequeueInputBuffer(20000);
            if (in >= 0) { codec.getInputBuffer(in).put(samples.get(i).data); codec.queueInputBuffer(in, 0, samples.get(i).data.length, samples.get(i).time, 0); }
            int out = codec.dequeueOutputBuffer(info, 1000);
            if (out >= 0) codec.releaseOutputBuffer(out, false);
        }
        codec.flush();
    }

    /** Sound, encoded and decoded: FLAC gives back every sample, the others the same tone for as long. */
    private static final class Recording implements Parts.Part {
        private static final String[] TYPES = {MediaFormat.MIMETYPE_AUDIO_FLAC, MediaFormat.MIMETYPE_AUDIO_AAC, MediaFormat.MIMETYPE_AUDIO_OPUS};

        @Override public String toString() { return "recording"; }

        @Override public String step(Random random) throws Exception {
            String type = TYPES[random.nextInt(TYPES.length)];
            boolean exact = type.equals(MediaFormat.MIMETYPE_AUDIO_FLAC);
            int rate = type.equals(MediaFormat.MIMETYPE_AUDIO_OPUS) || random.nextBoolean() ? 48000 : 44100, channels = 1 + random.nextInt(2);
            int frames = 10000 + random.nextInt(rate / 2), pitch = 300 + random.nextInt(2000);
            short[] pcm = Sounds.tone(frames, channels, rate, pitch);
            if (exact) for (int i = 0; i < pcm.length; i++) pcm[i] += (short) (random.nextInt(2000) - 1000);
            int disturbed = random.nextInt(3) == 0 ? 1 + random.nextInt(5) : 0;
            String text = type + " " + rate + " Hz, " + channels + " channels, " + frames + " frames of " + pitch + " Hz" + (disturbed > 0 ? ", flushed after " + disturbed : "");
            MediaFormat format = MediaFormat.createAudioFormat(type, rate, channels);
            format.setInteger(MediaFormat.KEY_BIT_RATE, 128000);
            if (type.equals(MediaFormat.MIMETYPE_AUDIO_AAC)) format.setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC);
            List<Sample> encoded = new ArrayList<>(), decoded = new ArrayList<>();
            MediaCodec encoder = MediaCodec.createEncoderByType(type);
            MediaFormat made;
            try {
                encoder.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                encoder.start();
                int[] at = {0};
                made = run(encoder, (codec, index) -> {
                    ByteBuffer buffer = codec.getInputBuffer(index).order(ByteOrder.nativeOrder());
                    int count = Math.min(pcm.length - at[0], buffer.remaining() / 2 / channels * channels);
                    buffer.asShortBuffer().put(pcm, at[0], count);
                    long time = at[0] / channels * 1000000L / rate;
                    at[0] += count;
                    boolean end = at[0] == pcm.length;
                    codec.queueInputBuffer(index, 0, count * 2, time, end ? MediaCodec.BUFFER_FLAG_END_OF_STREAM : 0);
                    return !end;
                }, into(encoded));
            } finally { encoder.release(); }
            MediaCodec decoder = MediaCodec.createDecoderByType(type);
            try {
                decoder.configure(made, null, null, 0);
                decoder.start();
                if (disturbed > 0) disturb(decoder, encoded, disturbed);
                run(decoder, samples(encoded, 0, encoded.size()), into(decoded));
            } finally { decoder.release(); }
            int bytes = 0;
            for (Sample sample : decoded) bytes += sample.data.length;
            ByteBuffer all = ByteBuffer.allocate(bytes).order(ByteOrder.nativeOrder());
            for (Sample sample : decoded) all.put(sample.data);
            short[] back = new short[bytes / 2];
            ((ByteBuffer) all.rewind()).order(ByteOrder.nativeOrder()).asShortBuffer().get(back);
            if (exact) {
                Parts.same(text + ": samples", pcm.length, back.length);
                for (int i = 0; i < pcm.length; i++) if (pcm[i] != back[i]) Parts.same(text + ": sample " + i, pcm[i], back[i]);
                return text;
            }
            int played = back.length / channels;
            // Android's Opus decoder drops the 80 ms before the place of a seek, which a flush is to it when the time isn't 0.
            int dropped = disturbed > 0 && type.equals(MediaFormat.MIMETYPE_AUDIO_OPUS) ? 3840 : 0;
            if (played < frames - 2100 - dropped || played > frames + 5000) Parts.same(text + ": frames", frames, played);
            for (int channel = 0; channel < channels; channel++) {
                int rises = 0, from = 3500, to = played * 3 / 4;  // AAC and Opus begin with a pause
                double energy = 0;
                for (int i = from; i < to; i++) {
                    int now = back[i * channels + channel], before = back[(i - 1) * channels + channel];
                    if (before < 0 && now >= 0) rises++;
                    energy += (double) now * now;
                }
                double heard = rises * (double) rate / (to - from), loud = Math.sqrt(energy / (to - from));
                if (Math.abs(heard - pitch) > 2.0 * rate / (to - from) + 5) Parts.same(text + ": pitch", pitch, heard);
                if (loud < 4500 || loud > 6800) Parts.same(text + ": loudness", 5657, loud);
            }
            return text;
        }

        @Override public void check() { }
        @Override public void close() { }
    }

    /** A short video whose every picture has other colours, so that a wrong, missing or misplaced one shows. */
    private static final class Video implements Parts.Part {
        private static final String[] TYPES = {MediaFormat.MIMETYPE_VIDEO_AVC, MediaFormat.MIMETYPE_VIDEO_HEVC, MediaFormat.MIMETYPE_VIDEO_VP8,
                MediaFormat.MIMETYPE_VIDEO_VP9, MediaFormat.MIMETYPE_VIDEO_AV1, MediaFormat.MIMETYPE_VIDEO_MPEG4};
        private static final int STEP = 40000, NEAR = 14;
        private final File file;
        private final int number;
        private String type;
        private int width, height, count;
        private long salt;
        private MediaFormat format;
        private final List<Sample> samples = new ArrayList<>();

        Video(File folder, int number) { file = new File(folder, "video" + number); this.number = number; }

        @Override public String toString() { return "video " + number; }

        /** Y of a quarter of a picture, or its U (4) or V (5). */
        private int colour(int picture, int place) { return 50 + (int) ((salt + picture * 37L + place * 53L) % 150); }

        private void fill(Image image, int picture) {
            for (int plane = 0; plane < 3; plane++) {
                Image.Plane each = image.getPlanes()[plane];
                ByteBuffer buffer = each.getBuffer();
                int wide = plane == 0 ? width : width / 2, high = plane == 0 ? height : height / 2;
                for (int y = 0; y < high; y++) for (int x = 0; x < wide; x++)
                    buffer.put(y * each.getRowStride() + x * each.getPixelStride(), (byte) colour(picture, plane > 0 ? 3 + plane : (x * 2 / wide) + 2 * (y * 2 / high)));
            }
        }

        private void look(Image image, int picture, String how) throws Parts.Wrong {
            Parts.same(how + ": size", width + "x" + height, image.getCropRect().width() + "x" + image.getCropRect().height());
            for (int place = 0; place < 6; place++) {
                int index = place < 4 ? 0 : place - 3, half = index == 0 ? 1 : 2;
                Image.Plane plane = image.getPlanes()[index];
                int wide = width / half, high = height / half, left = image.getCropRect().left / half, top = image.getCropRect().top / half, sum = 0;
                int x0 = place < 4 ? wide * (1 + 2 * (place % 2)) / 4 : wide / 2, y0 = place < 4 ? high * (1 + 2 * (place / 2)) / 4 : high / 2;
                for (int y = y0 - 2; y < y0 + 2; y++) for (int x = x0 - 2; x < x0 + 2; x++)
                    sum += plane.getBuffer().get((top + y) * plane.getRowStride() + (left + x) * plane.getPixelStride()) & 255;
                if (Math.abs(sum / 16 - colour(picture, place)) > NEAR)
                    Parts.same(how + ": picture " + picture + ", colour " + place, colour(picture, place), sum / 16);
            }
        }

        private String make(Random random) throws Exception {
            type = TYPES[random.nextInt(TYPES.length)];
            boolean small = type.equals(MediaFormat.MIMETYPE_VIDEO_MPEG4);
            width = small ? 176 : 2 * (32 + random.nextInt(160));
            height = small ? 144 : 2 * (32 + random.nextInt(120));
            count = 3 + random.nextInt(20);
            salt = random.nextInt(1000);
            String text = type + " " + width + "x" + height + ", " + count + " pictures";
            samples.clear();
            format = null;
            MediaFormat wanted = MediaFormat.createVideoFormat(type, width, height);
            wanted.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
            wanted.setInteger(MediaFormat.KEY_BIT_RATE, small ? 1500000 : 4000000);  // the limit of its profile is 2000000
            wanted.setInteger(MediaFormat.KEY_FRAME_RATE, 25);
            wanted.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, random.nextInt(2));
            MediaCodec encoder = MediaCodec.createEncoderByType(type);
            MediaFormat made;
            try {
                try {
                    encoder.configure(wanted, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
                    encoder.start();
                } catch (MediaCodec.CodecException error) {
                    throw new Parts.Wrong("Android: " + text + " by " + encoder.getName() + "\nhere:    " + error + " " + error.getDiagnosticInfo() + " " + error.getErrorCode());
                }
                int[] at = {0};
                made = run(encoder, (codec, index) -> {
                    if (at[0] == count) { codec.queueInputBuffer(index, 0, 0, count * (long) STEP, MediaCodec.BUFFER_FLAG_END_OF_STREAM); return false; }
                    int size = codec.getInputBuffer(index).capacity();
                    fill(codec.getInputImage(index), at[0]);
                    codec.queueInputBuffer(index, 0, Math.min(size, width * height * 3 / 2), at[0]++ * (long) STEP, 0);
                    return true;
                }, into(samples));
            } finally { encoder.release(); }
            Parts.same(text + ": encoded", count, samples.size());
            for (int i = 0; i < count; i++) Parts.same(text + ": time of " + i, i * (long) STEP, samples.get(i).time);
            MediaMuxer muxer = new MediaMuxer(file.getPath(), type.contains("vp") ? MediaMuxer.OutputFormat.MUXER_OUTPUT_WEBM : MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
            try {
                int track = muxer.addTrack(made);
                muxer.start();
                MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
                for (Sample sample : samples) {
                    info.set(0, sample.data.length, sample.time, sample.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME);
                    muxer.writeSampleData(track, ByteBuffer.wrap(sample.data), info);
                }
                muxer.stop();
            } finally { muxer.release(); }
            format = made;
            return "make " + text;
        }

        private String read(Random random) throws Exception {
            MediaExtractor extractor = new MediaExtractor();
            try {
                extractor.setDataSource(file.getPath());
                Parts.same("tracks", 1, extractor.getTrackCount());
                MediaFormat found = extractor.getTrackFormat(0);
                Parts.same("file", type + " " + width + "x" + height, found.getString(MediaFormat.KEY_MIME) + " " + found.getInteger(MediaFormat.KEY_WIDTH) + "x" + found.getInteger(MediaFormat.KEY_HEIGHT));
                extractor.selectTrack(0);
                ByteBuffer buffer = ByteBuffer.allocateDirect(1 << 20);
                int from = 0;
                if (random.nextBoolean()) {
                    int to = random.nextInt(count);
                    extractor.seekTo(to * (long) STEP + 1000, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
                    for (int i = 0; i <= to; i++) if ((samples.get(i).flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0) from = i;
                }
                for (int i = from; i < count; i++) {
                    buffer.clear();
                    int size = extractor.readSampleData(buffer, 0);
                    Parts.same("bytes of sample " + i, samples.get(i).data.length, size);
                    if (Math.abs(extractor.getSampleTime() - samples.get(i).time) > 1000) Parts.same("time of sample " + i, samples.get(i).time, extractor.getSampleTime());
                    Parts.same("more after " + i, i + 1 < count, extractor.advance());
                }
                return "read the file from " + from;
            } finally { extractor.release(); }
        }

        private String decode(Random random) throws Exception {
            int disturbed = random.nextInt(3) == 0 ? 1 + random.nextInt(6) : 0, to = 1 + random.nextInt(count);
            boolean surface = random.nextBoolean();
            String how = type + " " + width + "x" + height + " decoded" + (surface ? " to a surface" : "") + (disturbed > 0 ? " after a flush" : "");
            MediaCodec decoder = MediaCodec.createDecoderByType(type);
            how += " by " + decoder.getName();
            ImageReader reader = surface ? ImageReader.newInstance(width, height, ImageFormat.YUV_420_888, 4) : null;
            String what = how;
            int[] shown = {0};
            try {
                MediaFormat wanted = new MediaFormat(format);
                if (!surface) wanted.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
                decoder.configure(wanted, surface ? reader.getSurface() : null, null, 0);
                decoder.start();
                if (disturbed > 0) disturb(decoder, samples, disturbed);
                run(decoder, samples(samples, 0, to), (codec, index, info) -> {
                    if (info.size == 0 && (info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) { codec.releaseOutputBuffer(index, false); return; }
                    Parts.same(what + ": time of picture " + shown[0], shown[0] * (long) STEP, info.presentationTimeUs);
                    if (!surface) { look(codec.getOutputImage(index), shown[0]++, what); codec.releaseOutputBuffer(index, false); return; }
                    codec.releaseOutputBuffer(index, info.presentationTimeUs * 1000);
                    Image[] image = {null};
                    if (!Sounds.within(8000, () -> (image[0] = reader.acquireNextImage()) != null)) throw new Parts.Wrong("Android: " + what + ": picture " + shown[0] + "\nhere:    none arrives");
                    try { look(image[0], shown[0]++, what); } finally { image[0].close(); }
                });
                Parts.same(what + ": pictures", to, shown[0]);
            } finally {
                decoder.release();
                if (reader != null) reader.close();
            }
            return how + ", " + to + " pictures";
        }

        private String retrieve(Random random) throws Exception {
            MediaMetadataRetriever retriever = new MediaMetadataRetriever();
            try {
                retriever.setDataSource(file.getPath());
                Parts.same("width", width, retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_WIDTH));
                Parts.same("height", height, retriever.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_HEIGHT));
                int picture = random.nextInt(count);
                Bitmap bitmap = retriever.getFrameAtTime(picture * (long) STEP, MediaMetadataRetriever.OPTION_CLOSEST);
                if (bitmap == null) throw new Parts.Wrong("Android: " + type + " picture " + picture + "\nhere:    none");
                Parts.same("picture size", width + "x" + height, bitmap.getWidth() + "x" + bitmap.getHeight());
                int[] android = new int[4], here = new int[4];
                for (int i = 0; i < 4; i++) {
                    int pixel = bitmap.getPixel(width * (1 + 2 * (i % 2)) / 4, height * (1 + 2 * (i / 2)) / 4);
                    android[i] = colour(picture, i);
                    // Y of BT.601, of which clipped colours are a little off
                    here[i] = (int) (16 + 0.257 * Color.red(pixel) + 0.504 * Color.green(pixel) + 0.098 * Color.blue(pixel));
                }
                return "picture " + picture + " of the file: made " + Arrays.toString(android) + ", found " + Arrays.toString(here);
            } finally { retriever.release(); }
        }

        @Override public String step(Random random) throws Exception {
            int kind = random.nextInt(10);
            if (format == null || kind < 2) return make(random);
            return kind < 4 ? read(random) : kind < 9 ? decode(random) : retrieve(random);
        }

        @Override public void check() { }
        @Override public void close() { file.delete(); }
    }
}
