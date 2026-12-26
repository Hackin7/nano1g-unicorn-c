package io.github.hackin7.nano1g;

import java.io.File;
import java.util.Locale;

/** A music file waiting to be copied to the iPod, with the tags its player shows. */
final class Track {
    File file;
    String name;
    String title;
    String artist;
    String album;
    String genre;
    int milliseconds;
    int kilobits;
    int hertz;
    int number;
    int year;

    String extension() {
        int dot = name.lastIndexOf('.');
        return dot < 0 ? "" : name.substring(dot + 1).toLowerCase(Locale.ROOT);
    }
}
