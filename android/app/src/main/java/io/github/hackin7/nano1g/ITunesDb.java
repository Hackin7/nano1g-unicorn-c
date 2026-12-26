package io.github.hackin7.nano1g;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.List;

/** The song list Apple's firmware reads. It ignores music files that are not in here. */
final class ITunesDb {
    private static final int TITLE = 1;
    private static final int PATH = 2;
    private static final int ALBUM = 3;
    private static final int ARTIST = 4;
    private static final int GENRE = 5;
    private static final int KIND = 6;
    private static final int POSITION = 100;

    private final SecureRandom random = new SecureRandom();
    private final List<byte[]> songs = new ArrayList<>();
    private int lastId = 0x33;

    ITunesDb() {}

    ITunesDb(byte[] data) throws IOException {
        ByteBuffer in = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        try {
            check(in, 0, "mhbd");
            for (int at = in.getInt(4); at < data.length; at += size(in, at)) {
                check(in, at, "mhsd");
                if (in.getInt(at + 12) != 1) continue;
                int list = at + in.getInt(at + 4);
                check(in, list, "mhlt");
                int song = list + in.getInt(list + 4);
                for (int i = 0; i < in.getInt(list + 8); i++) {
                    check(in, song, "mhit");
                    byte[] copy = new byte[size(in, song)];
                    System.arraycopy(data, song, copy, 0, copy.length);
                    songs.add(copy);
                    lastId = Math.max(lastId, in.getInt(song + 16));
                    song += copy.length;
                }
            }
        } catch (IndexOutOfBoundsException e) {
            throw new IOException("the iPod's song list is damaged");
        }
    }

    private static void check(ByteBuffer in, int at, String tag) throws IOException {
        for (int i = 0; i < 4; i++)
            if (in.get(at + i) != tag.charAt(i)) throw new IOException("the iPod's song list is damaged");
    }

    private static int size(ByteBuffer in, int at) throws IOException {
        int size = in.getInt(at + 8);
        if (size < 12) throw new IOException("the iPod's song list is damaged");
        return size;
    }

    int count() {
        return songs.size();
    }

    boolean contains(Track track) {
        for (byte[] song : songs) {
            ByteBuffer in = ByteBuffer.wrap(song).order(ByteOrder.LITTLE_ENDIAN);
            if (in.getInt(0x24) == (int) track.file.length() && in.getInt(0x28) == track.milliseconds
                    && track.title.equals(text(in, TITLE))) return true;
        }
        return false;
    }

    private static String text(ByteBuffer song, int type) {
        for (int at = song.getInt(4); at + 40 <= song.capacity(); at += song.getInt(at + 8))
            if (song.getInt(at + 12) == type)
                return new String(song.array(), at + 40, song.getInt(at + 28), StandardCharsets.UTF_16LE);
        return "";
    }

    /** Adds a song stored at the given path, whose folders are separated by colons. */
    void add(Track track, String path) {
        String type = track.extension();
        boolean mp4 = type.equals("m4a") || type.equals("m4b") || type.equals("mp4") || type.equals("aac");
        String code = type.equals("mp3") ? "MP3 " : mp4 ? "M4A " : type.equals("wav") ? "WAV " : "AIFF";
        String kind = type.equals("mp3") ? "MPEG audio file" : mp4 ? "AAC audio file"
                : type.equals("wav") ? "WAV audio file" : "AIFF audio file";
        int[] types = {TITLE, ARTIST, ALBUM, GENRE, KIND, PATH};
        String[] texts = {track.title, track.artist, track.album, track.genre, kind, path};
        ByteArrayOutputStream strings = new ByteArrayOutputStream();
        int count = 0;
        for (int i = 0; i < types.length; i++) {
            if (texts[i] == null || texts[i].isEmpty()) continue;
            append(strings, string(types[i], texts[i]));
            count++;
        }
        int size = (int) track.file.length();
        long id = random.nextLong();
        ByteBuffer song = header("mhit", 584, 584 + strings.size(), count);
        song.putInt(0x10, ++lastId).putInt(0x14, 1);
        song.putInt(0x18, code.charAt(0) << 24 | code.charAt(1) << 16 | code.charAt(2) << 8 | code.charAt(3));
        song.putInt(0x24, size).putInt(0x28, track.milliseconds).putInt(0x2c, track.number);
        song.putInt(0x34, track.year).putInt(0x38, track.kilobits).putInt(0x3c, track.hertz << 16);
        song.putLong(0x70, id).putInt(0x7c, 0xffff0000).putFloat(0x88, track.hertz);
        song.putInt(0x90, type.equals("mp3") ? 0x0c : mp4 ? 0x33 : 0);
        song.putLong(0xa8, id).putInt(0xb0, 0x10000).putInt(0xd0, 1);
        song.putInt(0x12c, size).putInt(0x134, 0x80808080).putInt(0x138, 0x8080).putInt(0x168, 1);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        append(out, song.array());
        append(out, strings.toByteArray());
        songs.add(out.toByteArray());
    }

    byte[] toBytes() {
        ByteArrayOutputStream list = new ByteArrayOutputStream();
        append(list, header("mhlt", 92, songs.size(), 0).array());
        for (byte[] song : songs) append(list, song);
        byte[] playlists = playlists();
        ByteArrayOutputStream sections = new ByteArrayOutputStream();
        section(sections, 1, list.toByteArray());
        section(sections, 3, playlists);
        section(sections, 2, playlists);
        ByteBuffer head = header("mhbd", 244, 244 + sections.size(), 1);
        head.putInt(0x10, 0x30).putInt(0x14, 3).putLong(0x18, random.nextLong()).putInt(0x20, 1);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        append(out, head.array());
        append(out, sections.toByteArray());
        return out.toByteArray();
    }

    /** The one playlist every iPod has: its whole library. */
    private byte[] playlists() {
        ByteArrayOutputStream items = new ByteArrayOutputStream();
        append(items, string(TITLE, "iPod"));
        for (int i = 0; i < songs.size(); i++) {
            ByteBuffer item = header("mhip", 76, 120, 1);
            item.putInt(0x18, ByteBuffer.wrap(songs.get(i)).order(ByteOrder.LITTLE_ENDIAN).getInt(16));
            append(items, item.array());
            append(items, header("mhod", 24, 44, POSITION, 44).putInt(24, i).array());
        }
        ByteBuffer playlist = header("mhyp", 108, 108 + items.size(), 1);
        playlist.putInt(0x10, songs.size()).putInt(0x14, 1).putLong(0x1c, random.nextLong()).putInt(0x2c, 1);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        append(out, header("mhlp", 92, 1, 0).array());
        append(out, playlist.array());
        append(out, items.toByteArray());
        return out.toByteArray();
    }

    private static void section(ByteArrayOutputStream out, int type, byte[] content) {
        append(out, header("mhsd", 96, 96 + content.length, type).array());
        append(out, content);
    }

    private static byte[] string(int type, String text) {
        byte[] bytes = text.getBytes(StandardCharsets.UTF_16LE);
        ByteBuffer out = header("mhod", 24, 40 + bytes.length, type, 40 + bytes.length);
        out.putInt(24, 1).putInt(28, bytes.length).putInt(32, 1);
        System.arraycopy(bytes, 0, out.array(), 40, bytes.length);
        return out.array();
    }

    private static ByteBuffer header(String tag, int size, int total, int next) {
        return header(tag, size, total, next, size);
    }

    private static ByteBuffer header(String tag, int size, int total, int next, int room) {
        ByteBuffer out = ByteBuffer.allocate(room).order(ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < 4; i++) out.put(i, (byte) tag.charAt(i));
        return out.putInt(4, size).putInt(8, total).putInt(12, next);
    }

    private static void append(ByteArrayOutputStream out, byte[] bytes) {
        out.write(bytes, 0, bytes.length);
    }
}
