package io.github.hackin7.nano1g;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Builds an iPod nano disk from Apple's firmware download: Apple's firmware partition, then an
 * empty FAT32 volume holding a SysInfo file.
 *
 * The app boots it with tests/stage0_sysinfo_osos_probe.S, which reads SysInfo and osos from
 * fixed sectors, so both have to be where that loader expects them.
 */
final class AppleDisk {
    private static final int SECTOR = 512;
    private static final int FIRMWARE_START = 2048;
    private static final int FAT_START = 65536;
    private static final int FAT_SECTORS = 131072;
    private static final int DISK_SECTORS = FAT_START + FAT_SECTORS;

    private static final int LOADER_SYSINFO_SECTOR = 0x11f8d;
    private static final int LOADER_OSOS_SECTOR = 0x823;
    private static final int LOADER_OSOS_SECTORS = 10872;

    private static final int RESERVED = 32;
    private static final int FAT_SIZE = 1009;
    private static final int DATA_START = RESERVED + 2 * FAT_SIZE;
    private static final int CLUSTERS = FAT_SECTORS - DATA_START;

    private static final int ROOT = 2;
    private static final int CONTROL = 3;
    private static final int DEVICE = 4;
    private static final int ITUNES = 5;
    private static final int MUSIC = 6;
    private static final int SYSINFO = LOADER_SYSINFO_SECTOR - FAT_START - DATA_START + 2;
    private static final int SYSINFO_SIZE = 0x184;

    private AppleDisk() {}

    static void build(InputStream ipsw, File out) throws IOException {
        try (RandomAccessFile disk = new RandomAccessFile(out, "rw")) {
            disk.setLength(0);
            disk.setLength((long) DISK_SECTORS * SECTOR);
            checkFirmware(disk, writeFirmware(ipsw, disk));
            writePartitionTable(disk);
            writeVolume(disk);
            disk.getFD().sync();
        }
    }

    /** Returns the size of the firmware in bytes. */
    private static long writeFirmware(InputStream ipsw, RandomAccessFile disk) throws IOException {
        ZipInputStream zip = new ZipInputStream(new BufferedInputStream(ipsw, 1 << 16));
        for (ZipEntry entry; (entry = zip.getNextEntry()) != null; ) {
            if (!entry.getName().startsWith("Firmware-")) continue;
            long room = (long) (FAT_START - FIRMWARE_START) * SECTOR;
            long size = 0;
            disk.seek((long) FIRMWARE_START * SECTOR);
            byte[] buffer = new byte[1 << 16];
            for (int n; (n = zip.read(buffer)) > 0; ) {
                size += n;
                if (size > room) throw new IOException("this firmware is too big for a first-generation nano");
                disk.write(buffer, 0, n);
            }
            return size;
        }
        throw new IOException("this is not an iPod .ipsw file");
    }

    private static void checkFirmware(RandomAccessFile disk, long length) throws IOException {
        ByteBuffer header = read(disk, FIRMWARE_START, 1);
        if (header.getInt(0x100) != 0x5b68695d) throw new IOException("this is not iPod firmware");
        long directory = (header.getInt(0x104) & 0xffffffffL) + SECTOR;
        if (directory % SECTOR != 0 || directory / SECTOR >= FAT_START - FIRMWARE_START)
            throw new IOException("this is not iPod firmware");
        ByteBuffer entries = read(disk, FIRMWARE_START + (int) (directory / SECTOR), 1);
        for (int at = 0; at + 40 <= SECTOR && entries.getInt(at) != 0; at += 40) {
            if (entries.getInt(at + 4) != 0x6f736f73) continue; // "osos"
            long start = FIRMWARE_START + 1 + (entries.getInt(at + 12) & 0xffffffffL) / SECTOR;
            long size = entries.getInt(at + 16) & 0xffffffffL;
            if ((start - FIRMWARE_START) * SECTOR + size > length)
                throw new IOException("the firmware in this file is incomplete");
            if (start == LOADER_OSOS_SECTOR && size > 0 && size <= (long) LOADER_OSOS_SECTORS * SECTOR
                    && entries.getInt(at + 20) == 0x10000000) return;
            break;
        }
        throw new IOException("this firmware is not for a first-generation nano, or is an unsupported version");
    }

    private static void writePartitionTable(RandomAccessFile disk) throws IOException {
        ByteBuffer mbr = sector();
        partition(mbr, 0x1be, 0x00, FIRMWARE_START, FAT_START - FIRMWARE_START);
        partition(mbr, 0x1ce, 0x0b, FAT_START, FAT_SECTORS);
        write(disk, 0, sign(mbr));
    }

    private static void partition(ByteBuffer mbr, int at, int type, int start, int count) {
        mbr.put(at + 4, (byte) type).putInt(at + 8, start).putInt(at + 12, count);
    }

    private static void writeVolume(RandomAccessFile disk) throws IOException {
        ByteBuffer boot = sector();
        text(boot, 0, "\u00eb\u0058\u0090MSDOS5.0");
        boot.putShort(11, (short) SECTOR).put(13, (byte) 1).putShort(14, (short) RESERVED);
        boot.put(16, (byte) 2).put(21, (byte) 0xf8);
        boot.putShort(24, (short) 63).putShort(26, (short) 255);
        boot.putInt(28, FAT_START).putInt(32, FAT_SECTORS).putInt(36, FAT_SIZE);
        boot.putInt(44, ROOT).putShort(48, (short) 1).putShort(50, (short) 6);
        boot.put(64, (byte) 0x80).put(66, (byte) 0x29).putInt(67, 0x4e414e4f);
        text(boot, 71, "IPOD       FAT32   ");
        sign(boot);

        ByteBuffer info = sector();
        info.putInt(0, 0x41615252).putInt(484, 0x61417272);
        info.putInt(488, CLUSTERS - 6).putInt(492, MUSIC + 1);
        sign(info);
        for (int copy : new int[] {0, 6}) {
            write(disk, FAT_START + copy, boot);
            write(disk, FAT_START + copy + 1, info);
        }

        for (int fat = FAT_START + RESERVED; fat < FAT_START + DATA_START; fat += FAT_SIZE) {
            ByteBuffer first = sector();
            first.putInt(0, 0x0ffffff8).putInt(4, 0x0fffffff);
            for (int cluster = ROOT; cluster <= MUSIC; cluster++) first.putInt(cluster * 4, 0x0fffffff);
            write(disk, fat, first);
            ByteBuffer last = sector();
            last.putInt(SYSINFO * 4 % SECTOR, 0x0fffffff);
            write(disk, fat + SYSINFO * 4 / SECTOR, last);
        }

        ByteBuffer root = sector();
        entry(root, "IPOD       ", 0x08, 0, 0);
        named(root, "iPod_Control", "IPOD_C~1   ", 0x10, CONTROL, 0);
        write(disk, sectorOf(ROOT), root);
        ByteBuffer control = directory(CONTROL, 0);
        named(control, "Device", "DEVICE     ", 0x10, DEVICE, 0);
        named(control, "iTunes", "ITUNES     ", 0x10, ITUNES, 0);
        named(control, "Music", "MUSIC      ", 0x10, MUSIC, 0);
        write(disk, sectorOf(CONTROL), control);
        ByteBuffer device = directory(DEVICE, CONTROL);
        named(device, "SysInfo", "SYSINFO    ", 0x20, SYSINFO, SYSINFO_SIZE);
        write(disk, sectorOf(DEVICE), device);
        write(disk, sectorOf(ITUNES), directory(ITUNES, CONTROL));
        write(disk, sectorOf(MUSIC), directory(MUSIC, CONTROL));
        write(disk, sectorOf(SYSINFO), sysInfo());
    }

    /** Stands in for the file a real nano keeps on its disk; the serial number is a placeholder. */
    private static ByteBuffer sysInfo() {
        ByteBuffer info = sector();
        text(info, 0, "IsyS");
        info.putInt(4, SYSINFO_SIZE);
        text(info, 8, "nano1g");
        text(info, 0x20, "TEST0000001");
        info.putInt(0x84, 0x000c0005); // hardware revision: first-generation nano
        info.putInt(0xe0, 0x02000000); // 32 MB of SDRAM
        return info;
    }

    private static ByteBuffer directory(int self, int parent) {
        ByteBuffer dir = sector();
        entry(dir, ".          ", 0x10, self, 0);
        entry(dir, "..         ", 0x10, parent, 0);
        return dir;
    }

    /** Adds a long-name entry chain followed by its 8.3 entry. */
    private static void named(ByteBuffer dir, String name, String shortName, int attr, int cluster, int size) {
        int sum = 0;
        for (int i = 0; i < 11; i++) sum = ((sum >> 1 | sum << 7) + shortName.charAt(i)) & 0xff;
        int parts = (name.length() + 12) / 13;
        for (int part = parts; part > 0; part--) {
            int at = dir.position();
            dir.put(at, (byte) (part == parts ? part | 0x40 : part));
            dir.put(at + 11, (byte) 0x0f).put(at + 13, (byte) sum);
            for (int i = 0; i < 13; i++) {
                int from = (part - 1) * 13 + i;
                char c = from < name.length() ? name.charAt(from) : from == name.length() ? '\0' : '\uffff';
                dir.putChar(at + (i < 5 ? 1 + i * 2 : i < 11 ? 4 + i * 2 : 6 + i * 2), c);
            }
            dir.position(at + 32);
        }
        entry(dir, shortName, attr, cluster, size);
    }

    private static void entry(ByteBuffer dir, String shortName, int attr, int cluster, int size) {
        int at = dir.position();
        short date = (short) ((2007 - 1980) << 9 | 3 << 5 | 15);
        text(dir, at, shortName);
        dir.put(at + 11, (byte) attr).putShort(at + 16, date).putShort(at + 18, date);
        dir.putShort(at + 20, (short) (cluster >> 16)).putShort(at + 24, date);
        dir.putShort(at + 26, (short) cluster).putInt(at + 28, size);
        dir.position(at + 32);
    }

    private static int sectorOf(int cluster) {
        return FAT_START + DATA_START + cluster - 2;
    }

    private static ByteBuffer sector() {
        return ByteBuffer.allocate(SECTOR).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static ByteBuffer sign(ByteBuffer sector) {
        return sector.putShort(510, (short) 0xaa55);
    }

    private static void text(ByteBuffer to, int at, String text) {
        byte[] bytes = text.getBytes(StandardCharsets.ISO_8859_1);
        System.arraycopy(bytes, 0, to.array(), at, bytes.length);
    }

    private static ByteBuffer read(RandomAccessFile disk, int sector, int count) throws IOException {
        byte[] bytes = new byte[count * SECTOR];
        disk.seek((long) sector * SECTOR);
        disk.readFully(bytes);
        return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static void write(RandomAccessFile disk, int sector, ByteBuffer data) throws IOException {
        disk.seek((long) sector * SECTOR);
        disk.write(data.array());
    }
}
