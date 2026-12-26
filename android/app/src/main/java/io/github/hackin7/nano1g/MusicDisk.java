package io.github.hackin7.nano1g;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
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
            long free = volume.freeBytes();
            long needed = 0;
            for (Track track : tracks) needed += track.file.length();
            if (needed > free)
                throw new IOException("these songs need " + megabytes(needed + (1 << 20) - 1)
                        + " and the iPod has " + megabytes(free) + " free");
            int added = apple ? addToApple(volume, tracks) : addToRockbox(volume, tracks);
            volume.flush();
            return added;
        }
    }

    private static String megabytes(long bytes) {
        return (bytes >> 20) + " MB";
    }

    private static int addToRockbox(Fat32 volume, List<Track> tracks) throws IOException {
        int music = volume.directory(volume.root, "Music");
        int added = 0;
        for (Track track : tracks) {
            String name = fileName(track.name);
            Fat32.Entry same = volume.find(music, name);
            if (same != null && same.size == track.file.length()) continue;
            int dot = name.lastIndexOf('.');
            for (int i = 2; same != null; i++) {
                String other = name.substring(0, dot) + " (" + i + ")" + name.substring(dot);
                same = volume.find(music, other);
                if (same == null) name = other;
            }
            volume.addFile(music, name, track.file);
            added++;
        }
        return added;
    }

    private static int addToApple(Fat32 volume, List<Track> tracks) throws IOException {
        int control = volume.directory(volume.root, "iPod_Control");
        int itunes = volume.directory(control, "iTunes");
        int folder = volume.directory(volume.directory(control, "Music"), "F00");
        Fat32.Entry saved = volume.find(itunes, "iTunesDB");
        ITunesDb songs = saved != null && saved.size > 0 ? new ITunesDb(volume.readFile(saved)) : new ITunesDb();
        int added = 0;
        int number = songs.count();
        for (Track track : tracks) {
            if (songs.contains(track)) continue;
            String name;
            do name = String.format(java.util.Locale.ROOT, "S%05d.%s", ++number, track.extension());
            while (volume.find(folder, name) != null);
            volume.addFile(folder, name, track.file);
            songs.add(track, ":iPod_Control:Music:F00:" + name);
            added++;
        }
        if (added > 0) volume.writeFile(itunes, "iTunesDB", songs.toBytes());
        return added;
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
