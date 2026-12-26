package io.github.hackin7.nano1g;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * Adds files to the FAT32 volume in a disk image. Work on a copy of the image: the volume is only
 * consistent again after {@link #flush}.
 */
final class Fat32 {
    static final class Entry {
        String name;
        String shortName;
        boolean directory;
        int cluster;
        long size;
        private long at; // where its 8.3 entry is on the disk
    }

    private static final int SECTOR = 512;
    private static final int END = 0x0fffffff;

    private final RandomAccessFile disk;
    private final long start;
    private final int clusterSize;
    private final int fatStart;
    private final int fatCount;
    private final int fatSectors;
    private final int infoSector;
    private final long dataStart;
    private final int[] fat;
    final int root;
    private int next = 2;

    Fat32(RandomAccessFile disk) throws IOException {
        this.disk = disk;
        start = findVolume(disk);
        ByteBuffer boot = read(start, SECTOR);
        clusterSize = (boot.get(13) & 0xff) * SECTOR;
        fatStart = boot.getShort(14) & 0xffff;
        fatCount = boot.get(16);
        fatSectors = boot.getInt(36);
        root = boot.getInt(44);
        infoSector = boot.getShort(48) & 0xffff;
        dataStart = start + (fatStart + (long) fatCount * fatSectors) * SECTOR;
        long clusters = ((boot.getInt(32) & 0xffffffffL) * SECTOR - (dataStart - start)) / clusterSize;
        if (clusters < 1 || clusters + 2 > (long) fatSectors * SECTOR / 4)
            throw new IOException("the iPod's disk is damaged");
        fat = new int[(int) clusters + 2];
        read(start + (long) fatStart * SECTOR, fatSectors * SECTOR).asIntBuffer().get(fat);
    }

    private static long findVolume(RandomAccessFile disk) throws IOException {
        ByteBuffer mbr = read(disk, 0, SECTOR);
        List<Long> starts = new ArrayList<>();
        for (int at = 0x1be; at < 0x1fe; at += 16) {
            int type = mbr.get(at + 4) & 0xff;
            if (type == 0x0b || type == 0x0c) starts.add(mbr.getInt(at + 8) & 0xffffffffL);
            if (type != 0xee) continue;
            ByteBuffer gpt = read(disk, SECTOR, SECTOR);
            ByteBuffer entries = read(disk, gpt.getLong(72) * SECTOR, 32 * SECTOR);
            for (int entry = 0; entry + 128 <= entries.capacity(); entry += 128)
                if (entries.getLong(entry) != 0) starts.add(entries.getLong(entry + 32));
        }
        for (long sector : starts) {
            ByteBuffer boot = read(disk, sector * SECTOR, SECTOR);
            if (boot.getShort(510) == (short) 0xaa55 && boot.getShort(11) == SECTOR
                    && boot.getShort(22) == 0 && boot.getInt(36) != 0 && boot.get(13) != 0)
                return sector * SECTOR;
        }
        throw new IOException("the iPod's disk has no FAT32 volume");
    }

    long freeBytes() {
        long free = 0;
        for (int i = 2; i < fat.length; i++) if ((fat[i] & END) == 0) free++;
        return free * clusterSize;
    }

    /** Returns the named entry of a directory, or null. */
    Entry find(int directory, String name) throws IOException {
        for (Entry entry : list(directory))
            if (entry.name.equalsIgnoreCase(name) || entry.shortName.equalsIgnoreCase(name)) return entry;
        return null;
    }

    List<Entry> list(int directory) throws IOException {
        List<Entry> found = new ArrayList<>();
        StringBuilder longName = new StringBuilder();
        for (int cluster : chain(directory)) {
            ByteBuffer data = read(offset(cluster), clusterSize);
            for (int at = 0; at < clusterSize; at += 32) {
                int first = data.get(at) & 0xff;
                int attributes = data.get(at + 11) & 0xff;
                if (first == 0) return found;
                if (first == 0xe5) {
                    longName.setLength(0);
                } else if ((attributes & 0x3f) == 0x0f) {
                    if ((first & 0x40) != 0) longName.setLength(0);
                    StringBuilder part = new StringBuilder();
                    for (int i = 0; i < 13; i++) {
                        char c = data.getChar(at + nameOffset(i));
                        if (c == 0) break;
                        part.append(c);
                    }
                    longName.insert(0, part);
                } else {
                    if ((attributes & 0x08) == 0) {
                        Entry entry = new Entry();
                        StringBuilder text = new StringBuilder();
                        for (int i = 0; i < 11; i++) {
                            if (i == 8 && data.get(at + 8) != ' ') text.append('.');
                            if (data.get(at + i) != ' ') text.append((char) (data.get(at + i) & 0xff));
                        }
                        entry.shortName = text.toString();
                        entry.name = longName.length() > 0 ? longName.toString() : entry.shortName;
                        entry.directory = (attributes & 0x10) != 0;
                        entry.cluster = (data.getShort(at + 20) & 0xffff) << 16 | data.getShort(at + 26) & 0xffff;
                        entry.size = data.getInt(at + 28) & 0xffffffffL;
                        entry.at = offset(cluster) + at;
                        found.add(entry);
                    }
                    longName.setLength(0);
                }
            }
        }
        return found;
    }

    /** Returns the first cluster of a subdirectory, creating it if needed. */
    int directory(int parent, String name) throws IOException {
        Entry existing = find(parent, name);
        if (existing != null) {
            if (!existing.directory) throw new IOException(name + " is not a folder");
            return existing.cluster;
        }
        int cluster = allocate(0);
        ByteBuffer data = buffer(clusterSize);
        putEntry(data, 0, ".          ", 0x10, cluster, 0);
        putEntry(data, 32, "..         ", 0x10, parent == root ? 0 : parent, 0);
        write(offset(cluster), data);
        add(parent, name, 0x10, cluster, 0);
        return cluster;
    }

    void addFile(int directory, String name, File from) throws IOException {
        try (InputStream in = new FileInputStream(from)) {
            long size = from.length();
            if (size > 0xffffffffL) throw new IOException(name + " is too big");
            add(directory, name, 0x20, writeChain(in, size), size);
        }
    }

    /** Whether a file in the directory has the same contents, under any name. */
    boolean holds(int directory, File file) throws IOException {
        for (Entry entry : list(directory))
            if (!entry.directory && entry.size == file.length() && matches(entry, file)) return true;
        return false;
    }

    private boolean matches(Entry entry, File file) throws IOException {
        try (RandomAccessFile other = new RandomAccessFile(file, "r")) {
            long left = entry.size;
            if (left == 0) return true;
            for (int cluster : chain(entry.cluster)) {
                int count = (int) Math.min(clusterSize, left);
                byte[] theirs = new byte[count];
                other.readFully(theirs);
                if (!Arrays.equals(read(offset(cluster), count).array(), theirs)) return false;
                left -= count;
                if (left == 0) return true;
            }
        }
        throw new IOException("the iPod's disk is damaged");
    }

    byte[] readFile(Entry file) throws IOException {
        byte[] data = new byte[(int) file.size];
        int done = 0;
        if (data.length > 0) {
            for (int cluster : chain(file.cluster)) {
                int count = Math.min(clusterSize, data.length - done);
                disk.seek(offset(cluster));
                disk.readFully(data, done, count);
                done += count;
                if (done == data.length) break;
            }
        }
        if (done < data.length) throw new IOException("the iPod's disk is damaged");
        return data;
    }

    void writeFile(int directory, String name, byte[] data) throws IOException {
        Entry old = find(directory, name);
        if (old != null && old.directory) throw new IOException(name + " is a folder");
        int cluster = writeChain(new java.io.ByteArrayInputStream(data), data.length);
        if (old == null) {
            add(directory, name, 0x20, cluster, data.length);
            return;
        }
        if (old.cluster != 0) for (int used : chain(old.cluster)) fat[used] = 0;
        ByteBuffer entry = read(old.at, 32);
        entry.putShort(20, (short) (cluster >> 16)).putShort(26, (short) cluster).putInt(28, data.length);
        write(old.at, entry);
    }

    void flush() throws IOException {
        ByteBuffer table = buffer(fatSectors * SECTOR);
        table.asIntBuffer().put(fat);
        // Any entries past the last cluster are unused, and stay as they were.
        int used = fat.length * 4;
        for (int copy = 0; copy < fatCount; copy++) {
            disk.seek(start + (fatStart + (long) copy * fatSectors) * SECTOR);
            disk.write(table.array(), 0, used);
        }
        ByteBuffer info = read(start + (long) infoSector * SECTOR, SECTOR);
        if (info.getInt(0) == 0x41615252) {
            info.putInt(488, (int) (freeBytes() / clusterSize)).putInt(492, next);
            write(start + (long) infoSector * SECTOR, info);
        }
        disk.getFD().sync();
    }

    private int writeChain(InputStream in, long size) throws IOException {
        int first = 0;
        int last = 0;
        byte[] data = new byte[clusterSize];
        for (long left = size; left > 0; ) {
            int count = (int) Math.min(clusterSize, left);
            for (int done = 0; done < count; ) {
                int n = in.read(data, done, count - done);
                if (n < 0) throw new IOException("the file changed while it was being copied");
                done += n;
            }
            last = allocate(last);
            if (first == 0) first = last;
            disk.seek(offset(last));
            disk.write(data, 0, count);
            left -= count;
        }
        return first;
    }

    private int allocate(int previous) throws IOException {
        for (int tries = 2; tries < fat.length; tries++) {
            int cluster = next;
            next = next + 1 < fat.length ? next + 1 : 2;
            if ((fat[cluster] & END) != 0) continue;
            fat[cluster] = END;
            if (previous != 0) fat[previous] = cluster;
            return cluster;
        }
        throw new IOException("the iPod is full");
    }

    private List<Integer> chain(int first) throws IOException {
        List<Integer> clusters = new ArrayList<>();
        for (int cluster = first; cluster < 0x0ffffff8; cluster = fat[cluster] & END) {
            if (cluster < 2 || cluster >= fat.length || clusters.size() > fat.length)
                throw new IOException("the iPod's disk is damaged");
            clusters.add(cluster);
        }
        return clusters;
    }

    private void add(int directory, String name, int attributes, int cluster, long size) throws IOException {
        String shortName = shortName(directory, name);
        int parts = (name.length() + 12) / 13;
        ByteBuffer entries = buffer((parts + 1) * 32);
        int sum = 0;
        for (int i = 0; i < 11; i++) sum = ((sum >> 1 | sum << 7) + shortName.charAt(i)) & 0xff;
        for (int part = parts; part > 0; part--) {
            int at = (parts - part) * 32;
            entries.put(at, (byte) (part == parts ? part | 0x40 : part));
            entries.put(at + 11, (byte) 0x0f).put(at + 13, (byte) sum);
            for (int i = 0; i < 13; i++) {
                int from = (part - 1) * 13 + i;
                entries.putChar(at + nameOffset(i),
                        from < name.length() ? name.charAt(from) : from == name.length() ? '\0' : '\uffff');
            }
        }
        putEntry(entries, parts * 32, shortName, attributes, cluster, size);

        List<Long> slots = freeSlots(directory, parts + 1);
        for (int i = 0; i <= parts; i++) {
            disk.seek(slots.get(i));
            disk.write(entries.array(), i * 32, 32);
        }
    }

    /** Finds consecutive unused entries, extending the directory if it is full. */
    private List<Long> freeSlots(int directory, int count) throws IOException {
        List<Long> slots = new ArrayList<>();
        int last = 0;
        for (int cluster : chain(directory)) {
            last = cluster;
            ByteBuffer data = read(offset(cluster), clusterSize);
            for (int at = 0; at < clusterSize; at += 32) {
                int first = data.get(at) & 0xff;
                if (first != 0 && first != 0xe5) slots.clear();
                else slots.add(offset(cluster) + at);
                if (slots.size() == count) return slots;
            }
        }
        while (slots.size() < count) {
            last = allocate(last);
            write(offset(last), buffer(clusterSize));
            for (int at = 0; at < clusterSize; at += 32) slots.add(offset(last) + at);
        }
        return slots;
    }

    private String shortName(int directory, String name) throws IOException {
        int dot = name.lastIndexOf('.');
        String base = clean(dot > 0 ? name.substring(0, dot) : name);
        String extension = dot > 0 ? clean(name.substring(dot + 1)) : "";
        if (extension.length() > 3) extension = extension.substring(0, 3);
        List<Entry> entries = list(directory);
        for (int number = 0; ; number++) {
            String tail = number == 0 ? "" : "~" + number;
            String start = base.length() > 8 - tail.length() ? base.substring(0, 8 - tail.length()) : base;
            if (number == 0 && base.length() > 8) continue;
            String full = start + tail + (extension.isEmpty() ? "" : "." + extension);
            boolean taken = false;
            for (Entry entry : entries) taken |= entry.shortName.equalsIgnoreCase(full);
            if (!taken) return String.format(Locale.ROOT, "%-8s%-3s", start + tail, extension);
        }
    }

    private static String clean(String text) {
        String cleaned = text.toUpperCase(Locale.ROOT).replaceAll("[^A-Z0-9_-]", "");
        return cleaned.isEmpty() ? "_" : cleaned;
    }

    private static void putEntry(ByteBuffer to, int at, String shortName, int attributes, int cluster, long size) {
        short date = (short) ((2007 - 1980) << 9 | 3 << 5 | 15);
        for (int i = 0; i < 11; i++) to.put(at + i, (byte) shortName.charAt(i));
        to.put(at + 11, (byte) attributes).putShort(at + 16, date).putShort(at + 18, date);
        to.putShort(at + 20, (short) (cluster >> 16)).putShort(at + 24, date);
        to.putShort(at + 26, (short) cluster).putInt(at + 28, (int) size);
    }

    private static int nameOffset(int i) {
        return i < 5 ? 1 + i * 2 : i < 11 ? 4 + i * 2 : 6 + i * 2;
    }

    private long offset(int cluster) {
        return dataStart + (cluster - 2L) * clusterSize;
    }

    private static ByteBuffer buffer(int size) {
        return ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN);
    }

    private ByteBuffer read(long at, int size) throws IOException {
        return read(disk, at, size);
    }

    private static ByteBuffer read(RandomAccessFile disk, long at, int size) throws IOException {
        byte[] data = new byte[size];
        disk.seek(at);
        disk.readFully(data);
        return ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
    }

    private void write(long at, ByteBuffer data) throws IOException {
        disk.seek(at);
        disk.write(data.array());
    }
}
