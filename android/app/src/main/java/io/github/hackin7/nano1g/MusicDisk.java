package io.github.hackin7.nano1g;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

/** Copies music into a disk image, where Rockbox or Apple's firmware looks for it. */
final class MusicDisk {
    /** What Apple's firmware can play. */
    private static final Set<String> APPLE = new HashSet<>(Arrays.asList(
            "mp3", "m4a", "m4b", "wav", "aif", "aiff"));
    /** What the codecs on the Rockbox disk can play. */
    private static final Set<String> ROCKBOX = new HashSet<>(Arrays.asList(
            "mp3", "mp2", "mpa", "m4a", "m4b", "mp4", "aac", "wav", "aif", "aiff", "flac", "ogg", "oga", "opus",
            "wma", "ape", "mpc", "wv", "tta", "shn", "spx", "ac3", "au", "mod", "sid", "nsf", "spc"));

    private MusicDisk() {}

    static boolean plays(boolean apple, String extension) {
        return (apple ? APPLE : ROCKBOX).contains(extension);
    }

    /** Returns how many tracks were new. The image is damaged if this throws, so pass a copy. */
    static int add(File image, boolean apple, List<Track> tracks) throws IOException {
        try (RandomAccessFile disk = new RandomAccessFile(image, "rw")) {
            Fat32 volume = new Fat32(disk);
            int folder = apple
                    ? volume.directory(volume.directory(volume.directory(volume.root, "iPod_Control"), "Music"), "F00")
                    : volume.directory(volume.root, "Music");
            List<Track> fresh = new ArrayList<>();
            long needed = 0;
            for (Track track : tracks) {
                if (volume.holds(folder, track.file) || holds(fresh, track.file)) continue;
                fresh.add(track);
                needed += track.file.length();
            }
            long free = volume.freeBytes();
            if (needed > free)
                throw new IOException("these songs need " + megabytes(needed + (1 << 20) - 1)
                        + " and the iPod has " + megabytes(free) + " free");
            if (fresh.isEmpty()) return 0;
            if (apple) addToApple(volume, folder, fresh);
            else addToRockbox(volume, folder, fresh);
            volume.flush();
            return fresh.size();
        }
    }

    private static boolean holds(List<Track> tracks, File file) throws IOException {
        for (Track track : tracks)
            if (track.file.length() == file.length() && matches(track.file, file)) return true;
        return false;
    }

    private static boolean matches(File one, File two) throws IOException {
        try (InputStream a = new BufferedInputStream(new FileInputStream(one));
                InputStream b = new BufferedInputStream(new FileInputStream(two))) {
            int next;
            do {
                next = a.read();
                if (next != b.read()) return false;
            } while (next >= 0);
            return true;
        }
    }

    private static String megabytes(long bytes) {
        return (bytes >> 20) + " MB";
    }

    private static void addToRockbox(Fat32 volume, int folder, List<Track> tracks) throws IOException {
        for (Track track : tracks) {
            String first = fileName(track.name);
            int dot = first.lastIndexOf('.');
            String name = first;
            for (int i = 2; volume.find(folder, name) != null; i++)
                name = first.substring(0, dot) + " (" + i + ")" + first.substring(dot);
            volume.addFile(folder, name, track.file);
        }
    }

    private static void addToApple(Fat32 volume, int folder, List<Track> tracks) throws IOException {
        int itunes = volume.directory(volume.directory(volume.root, "iPod_Control"), "iTunes");
        Fat32.Entry saved = volume.find(itunes, "iTunesDB");
        ITunesDb songs = saved != null && saved.size > 0 ? new ITunesDb(volume.readFile(saved)) : new ITunesDb();
        int number = songs.count();
        for (Track track : tracks) {
            String name;
            do name = String.format(Locale.ROOT, "S%05d.%s", ++number, track.extension());
            while (volume.find(folder, name) != null);
            volume.addFile(folder, name, track.file);
            songs.add(track, ":iPod_Control:Music:F00:" + name);
        }
        volume.writeFile(itunes, "iTunesDB", songs.toBytes());
    }

    /** Drops the characters FAT does not allow. */
    private static String fileName(String name) {
        String clean = name.replaceAll("[\\x00-\\x1f\"*/:<>?\\\\|]", "_").trim();
        int dot = clean.lastIndexOf('.');
        String base = clean.substring(0, dot).trim();
        if (base.length() > 120) base = base.substring(0, 120).trim();
        return (base.isEmpty() ? "Track" : base) + clean.substring(dot);
    }
}
