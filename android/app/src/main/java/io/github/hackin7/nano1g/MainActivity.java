package io.github.hackin7.nano1g;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.ProgressDialog;
import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.Intent;
import android.database.Cursor;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.OpenableColumns;
import android.util.Log;
import android.webkit.JavascriptInterface;
import android.webkit.MimeTypeMap;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.URL;
import java.net.UnknownHostException;
import java.security.DigestInputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Runs the native emulator as a child process and shows its web UI. */
public final class MainActivity extends Activity {
    private static final String TAG = "nano1g";
    private static final String FIRMWARE = "rockbox.ipod";
    private static final String DISK = "ipodhd-rockbox-nano-gpt.img";
    private static final String SAVED_DISK = "ipod-disk.img";
    private static final String APPLE_LOADER = "apple-loader.bin";
    private static final String APPLE_DISK = "apple-disk.img";
    private static final String APPLE_INSTALLED = "apple-installed.img";
    private static final String APPLE_URL = "https://secure-appldnld.apple.com/iPod/SBML/osx/bundles/"
            + "061-3190.20070315.p0oj7/iPod_14.1.3.1.ipsw";
    private static final String APPLE_SHA256 =
            "ec7f464fac1a6147658a2a4c7a36d9054c66dac62d0adf164b196d635d1568e7";
    private static final String USE_APPLE = "use_apple";
    private static final String MUSIC_DISK = "music-disk.part";
    private static final int PICK_IPSW = 1;
    private static final int PICK_MUSIC = 2;
    private static final Object DISK_LOCK = new Object();
    private static final int SIGCONT = 18;
    private static final int SIGTSTP = 20;

    private final Handler main = new Handler(Looper.getMainLooper());
    private WebView web;
    private String url;
    private Process emulator;
    private boolean visible;
    private volatile boolean destroyed;
    // Counts starts, so an emulator that was replaced before it reported back is stopped.
    private volatile int start;
    private Install install;
    private AddMusic addMusic;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        web = new WebView(this);
        web.setBackgroundColor(getColor(R.color.desk));
        web.getSettings().setJavaScriptEnabled(true);
        web.getSettings().setMediaPlaybackRequiresUserGesture(false);
        web.setWebViewClient(new WebViewClient() {
            @Override
            public void onReceivedError(WebView v, WebResourceRequest request, WebResourceError error) {
                // The emulator may still be opening its socket.
                if (request.isForMainFrame() && emulatorAlive())
                    main.postDelayed(() -> { if (!destroyed) v.loadUrl(url); }, 200);
            }

            @Override
            public boolean shouldOverrideUrlLoading(WebView v, WebResourceRequest request) {
                return !request.getUrl().toString().startsWith(url);
            }
        });
        web.addJavascriptInterface(new Object() {
            @JavascriptInterface
            public void chooseFirmware() {
                main.post(MainActivity.this::chooseFirmware);
            }

            @JavascriptInterface
            public void chooseMusic() {
                main.post(MainActivity.this::chooseMusic);
            }
        }, "nanoApp");
        setContentView(web);
        startEmulator();
    }

    private void startEmulator() {
        int id = ++start;
        new Thread(() -> {
            // The previous emulator may still be saving the disk this one is about to load.
            synchronized (DISK_LOCK) {
                if (!destroyed && id == start) runEmulator(id);
            }
        }, "emulator").start();
    }

    private void restartEmulator(boolean useApple) {
        getPreferences(MODE_PRIVATE).edit().putBoolean(USE_APPLE, useApple).apply();
        web.loadUrl("about:blank");
        start++;
        stopEmulator();
        startEmulator();
    }

    private boolean appleInstalled() {
        return file(APPLE_DISK).exists() || file(APPLE_INSTALLED).exists();
    }

    private boolean usingApple() {
        return getPreferences(MODE_PRIVATE).getBoolean(USE_APPLE, false) && appleInstalled();
    }

    private File file(String name) {
        return new File(getFilesDir(), name);
    }

    private void runEmulator(int id) {
        try {
            // Left behind if Android killed the emulator during a save.
            File[] partial = getFilesDir().listFiles((dir, name) -> name.startsWith(SAVED_DISK + ".part")
                    || name.startsWith(APPLE_DISK + ".part") || name.equals(MUSIC_DISK));
            if (partial != null) for (File file : partial) file.delete();
            int port = freePort();
            boolean apple = usingApple();
            File saved = file(apple ? APPLE_DISK : SAVED_DISK);
            ProcessBuilder builder = new ProcessBuilder(
                    getApplicationInfo().nativeLibraryDir + "/libnano1g.so",
                    "--run", apple ? "apple-stage0" : "rockbox", "--run-forever",
                    "--disk-out", saved.getPath(),
                    "--web", Integer.toString(port));
            Map<String, String> env = builder.environment();
            if (apple) {
                File installed = file(APPLE_INSTALLED);
                if (installed.exists() && !installed.renameTo(saved))
                    throw new IOException("cannot write " + saved);
                env.put("NANO1G_APPLE_STAGE0", extract(APPLE_LOADER).getPath());
                env.put("NANO1G_APPLE_DISK", saved.getPath());
            } else {
                File seed = extract(DISK);
                env.put("NANO1G_ROCKBOX_FIRMWARE", extract(FIRMWARE).getPath());
                env.put("NANO1G_ROCKBOX_DISK", (saved.length() == seed.length() ? saved : seed).getPath());
            }
            builder.directory(getFilesDir());
            builder.redirectErrorStream(true);
            Process process = builder.start();
            main.post(() -> onStarted(process, port, id));
            try (BufferedReader out = new BufferedReader(new InputStreamReader(process.getInputStream()))) {
                for (String line; (line = out.readLine()) != null; ) Log.i(TAG, line);
            } finally {
                waitForExit(process);
            }
            Log.i(TAG, "emulator exited");
        } catch (IOException e) {
            // Stopping the emulator closes the pipe this thread is reading.
            if (destroyed || id != start) return;
            Log.e(TAG, "cannot start the emulator", e);
            main.post(() -> Toast.makeText(this, getString(R.string.start_failed, e.getMessage()),
                    Toast.LENGTH_LONG).show());
        }
    }

    private static void waitForExit(Process process) {
        try {
            process.waitFor();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    private void onStarted(Process process, int port, int id) {
        if (destroyed || id != start) {
            process.destroy();
            return;
        }
        emulator = process;
        if (!visible) signal(SIGTSTP);
        url = "http://127.0.0.1:" + port + "/";
        web.loadUrl(url);
    }

    private void chooseFirmware() {
        if (destroyed || install != null || addMusic != null) return;
        boolean apple = usingApple();
        List<String> names = new ArrayList<>();
        List<Runnable> actions = new ArrayList<>();
        names.add(apple ? getString(R.string.rockbox) : getString(R.string.current, getString(R.string.rockbox)));
        actions.add(() -> { if (apple) restartEmulator(false); });
        if (appleInstalled()) {
            names.add(apple ? getString(R.string.current, getString(R.string.apple)) : getString(R.string.apple));
            actions.add(() -> { if (!apple) restartEmulator(true); });
        }
        names.add(getString(R.string.download));
        actions.add(() -> confirmReplace(() -> install(null)));
        names.add(getString(R.string.pick));
        actions.add(() -> confirmReplace(this::pickIpsw));
        new AlertDialog.Builder(this)
                .setTitle(R.string.choose_firmware)
                .setItems(names.toArray(new String[0]), (dialog, which) -> actions.get(which).run())
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void confirmReplace(Runnable action) {
        if (!appleInstalled()) {
            action.run();
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle(R.string.replace_title)
                .setMessage(R.string.replace_message)
                .setPositiveButton(R.string.replace, (dialog, which) -> action.run())
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    private void pickIpsw() {
        // Android has no registered type for .ipsw, so every file has to be offered.
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*");
        try {
            startActivityForResult(intent, PICK_IPSW);
        } catch (ActivityNotFoundException e) {
            Toast.makeText(this, R.string.no_picker, Toast.LENGTH_LONG).show();
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        if (request == PICK_IPSW && result == RESULT_OK && data != null && data.getData() != null)
            install(data.getData());
        if (request == PICK_MUSIC && result == RESULT_OK && data != null) addMusic(data);
    }

    private void chooseMusic() {
        if (destroyed || install != null || addMusic != null) return;
        // Files some apps do not label as audio, such as .ogg, need their own types.
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                .putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"audio/*", "application/ogg", "video/mp4"})
                .putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
        try {
            startActivityForResult(intent, PICK_MUSIC);
        } catch (ActivityNotFoundException e) {
            Toast.makeText(this, R.string.no_picker, Toast.LENGTH_LONG).show();
        }
    }

    private void addMusic(Intent data) {
        if (install != null || addMusic != null) return;
        List<Uri> songs = new ArrayList<>();
        ClipData clip = data.getClipData();
        if (clip != null) for (int i = 0; i < clip.getItemCount(); i++) songs.add(clip.getItemAt(i).getUri());
        else if (data.getData() != null) songs.add(data.getData());
        if (songs.isEmpty()) return;
        addMusic = new AddMusic(songs, usingApple());
        addMusic.dialog.show();
        new Thread(addMusic, "music").start();
    }

    /** Copies songs onto the disk of the firmware that is running, then restarts it to find them. */
    private final class AddMusic implements Runnable {
        final ProgressDialog dialog = new ProgressDialog(MainActivity.this);
        private final List<Uri> songs;
        private final boolean apple;
        private final List<String> skipped = new ArrayList<>();
        private final File folder = new File(getCacheDir(), "music");
        private volatile boolean cancelled;
        private volatile boolean stopped;

        AddMusic(List<Uri> songs, boolean apple) {
            this.songs = songs;
            this.apple = apple;
            dialog.setMessage(getString(R.string.adding_music));
            dialog.setProgressStyle(ProgressDialog.STYLE_HORIZONTAL);
            dialog.setProgressNumberFormat(null);
            dialog.setMax(songs.size());
            dialog.setCancelable(false);
            dialog.setButton(AlertDialog.BUTTON_NEGATIVE, getString(android.R.string.cancel),
                    (d, which) -> cancelled = true);
        }

        @Override
        public void run() {
            int added = 0;
            String error = null;
            try {
                clear();
                if (!folder.isDirectory() && !folder.mkdirs()) throw new IOException("cannot write " + folder);
                List<Track> tracks = new ArrayList<>();
                for (Uri song : songs) {
                    if (cancelled || destroyed) break;
                    Track track = fetch(song, new File(folder, Integer.toString(tracks.size())));
                    if (track != null) tracks.add(track);
                    main.post(() -> dialog.incrementProgressBy(1));
                }
                if (!tracks.isEmpty() && !cancelled && !destroyed) added = store(tracks);
            } catch (IOException | RuntimeException e) {
                if (!cancelled) Log.e(TAG, "cannot add music", e);
                error = e.getMessage() != null ? e.getMessage() : e.toString();
            }
            clear();
            int count = added;
            String message = error;
            main.post(() -> finish(count, message));
        }

        private void clear() {
            File[] files = folder.listFiles();
            if (files != null) for (File file : files) file.delete();
        }

        /** Copies a picked file and reads its tags. Returns null, and notes why, if it cannot be used. */
        private Track fetch(Uri uri, File to) throws IOException {
            Track track = new Track();
            track.name = displayName(uri);
            if (!MusicDisk.plays(apple, track.extension())) return cannotPlay(track);
            try (InputStream in = getContentResolver().openInputStream(uri)) {
                if (in == null) throw new IOException("no data");
                try (OutputStream out = new FileOutputStream(to)) {
                    byte[] buffer = new byte[1 << 16];
                    for (int n; (n = in.read(buffer)) >= 0; ) {
                        if (cancelled || destroyed) throw new IOException("cancelled");
                        out.write(buffer, 0, n);
                    }
                }
            } catch (IOException | RuntimeException e) {
                if (cancelled || destroyed) return null;
                if (getCacheDir().getUsableSpace() < 1 << 20) throw new IOException("this phone is out of storage");
                Log.w(TAG, "cannot read " + track.name, e);
                skipped.add(getString(R.string.cannot_read, track.name));
                return null;
            }
            track.file = to;
            readTags(track);
            // Rockbox reads the file itself, and plays types Android does not know.
            return to.length() == 0 || apple && track.milliseconds <= 0 ? cannotPlay(track) : track;
        }

        private Track cannotPlay(Track track) {
            skipped.add(getString(R.string.cannot_play, track.name,
                    getString(apple ? R.string.apple : R.string.rockbox)));
            return null;
        }

        private String displayName(Uri uri) {
            String name = null;
            try (Cursor row = getContentResolver().query(uri, new String[] {OpenableColumns.DISPLAY_NAME},
                    null, null, null)) {
                if (row != null && row.moveToFirst()) name = row.getString(0);
            } catch (RuntimeException e) {
                Log.w(TAG, "no name for " + uri, e);
            }
            if (name == null) name = uri.getLastPathSegment();
            if (name == null) name = "";
            if (name.indexOf('.') < 0) {
                String type = MimeTypeMap.getSingleton().getExtensionFromMimeType(getContentResolver().getType(uri));
                if (type != null) name += "." + type;
            }
            return name;
        }

        private void readTags(Track track) {
            MediaMetadataRetriever tags = new MediaMetadataRetriever();
            MediaExtractor audio = new MediaExtractor();
            try {
                tags.setDataSource(track.file.getPath());
                track.title = tags.extractMetadata(MediaMetadataRetriever.METADATA_KEY_TITLE);
                track.artist = tags.extractMetadata(MediaMetadataRetriever.METADATA_KEY_ARTIST);
                track.album = tags.extractMetadata(MediaMetadataRetriever.METADATA_KEY_ALBUM);
                track.genre = tags.extractMetadata(MediaMetadataRetriever.METADATA_KEY_GENRE);
                track.milliseconds = number(tags, MediaMetadataRetriever.METADATA_KEY_DURATION);
                track.kilobits = number(tags, MediaMetadataRetriever.METADATA_KEY_BITRATE) / 1000;
                track.number = number(tags, MediaMetadataRetriever.METADATA_KEY_CD_TRACK_NUMBER);
                track.year = number(tags, MediaMetadataRetriever.METADATA_KEY_YEAR);
                audio.setDataSource(track.file.getPath());
                for (int i = 0; i < audio.getTrackCount(); i++) {
                    MediaFormat format = audio.getTrackFormat(i);
                    if (format.containsKey(MediaFormat.KEY_SAMPLE_RATE))
                        track.hertz = format.getInteger(MediaFormat.KEY_SAMPLE_RATE);
                }
            } catch (IOException | RuntimeException e) {
                Log.w(TAG, "no tags in " + track.name, e);
            } finally {
                audio.release();
                try {
                    tags.release();
                } catch (Exception e) {
                    Log.w(TAG, "cannot close " + track.name, e);
                }
            }
            if (track.title == null || track.title.trim().isEmpty())
                track.title = track.name.substring(0, track.name.lastIndexOf('.'));
            if (track.hertz <= 0) track.hertz = 44100;
        }

        private int number(MediaMetadataRetriever tags, int key) {
            String text = tags.extractMetadata(key);
            Matcher digits = Pattern.compile("^\\d{1,9}").matcher(text != null ? text : "");
            return digits.find() ? Integer.parseInt(digits.group()) : 0;
        }

        /** Edits a copy of the disk, so a failure leaves the iPod as it was. */
        private int store(List<Track> tracks) throws IOException {
            main.post(() -> {
                if (destroyed || cancelled) return;
                // The emulator saves its disk as it stops, and would overwrite the new one.
                stopped = true;
                dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setEnabled(false);
                web.loadUrl("about:blank");
                start++;
                stopEmulator();
                synchronized (this) { notifyAll(); }
            });
            synchronized (this) {
                while (!stopped) {
                    if (cancelled || destroyed) return 0;
                    try {
                        wait(200);
                    } catch (InterruptedException e) {
                        throw new IOException(e);
                    }
                }
            }
            synchronized (DISK_LOCK) {
                File saved = file(apple ? APPLE_DISK : SAVED_DISK);
                File from = saved;
                if (apple) {
                    if (file(APPLE_INSTALLED).exists()) from = file(APPLE_INSTALLED);
                } else {
                    File seed = extract(DISK);
                    if (saved.length() != seed.length()) from = seed;
                }
                File part = file(MUSIC_DISK);
                try {
                    try (InputStream in = new FileInputStream(from); OutputStream out = new FileOutputStream(part)) {
                        byte[] buffer = new byte[1 << 16];
                        for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
                    }
                    int added = MusicDisk.add(part, apple, tracks);
                    if (added > 0 && !part.renameTo(from.getName().equals(APPLE_INSTALLED) ? from : saved))
                        throw new IOException("cannot save the disk");
                    return added;
                } finally {
                    part.delete();
                }
            }
        }

        private void finish(int added, String error) {
            addMusic = null;
            if (destroyed) return;
            dialog.dismiss();
            if (stopped) startEmulator();
            if (cancelled && !stopped) return;
            StringBuilder text = new StringBuilder();
            if (error != null) text.append(getString(R.string.music_failed, error));
            else if (added > 0) text.append(getString(R.string.music_added, added, songs.size()));
            else if (skipped.size() < songs.size()) text.append(getString(R.string.music_present));
            if (!skipped.isEmpty()) {
                if (text.length() > 0) text.append("\n\n");
                text.append(getString(R.string.music_skipped, String.join("\n", skipped)));
            }
            new AlertDialog.Builder(MainActivity.this).setMessage(text)
                    .setPositiveButton(android.R.string.ok, null).show();
        }
    }

    /** Installs the given .ipsw, or downloads Apple's when there is none. */
    private void install(Uri ipsw) {
        if (install != null || addMusic != null) return;
        install = new Install(ipsw);
        install.dialog.show();
        new Thread(install, "install").start();
    }

    private final class Install implements Runnable {
        final ProgressDialog dialog = new ProgressDialog(MainActivity.this);
        private final Uri ipsw;
        private volatile boolean cancelled;

        Install(Uri ipsw) {
            this.ipsw = ipsw;
            dialog.setMessage(getString(R.string.installing));
            dialog.setCancelable(false);
            dialog.setButton(AlertDialog.BUTTON_NEGATIVE, getString(android.R.string.cancel),
                    (d, which) -> cancelled = true);
        }

        @Override
        public void run() {
            File part = null;
            String error = null;
            try {
                part = File.createTempFile("apple", ".img", getCacheDir());
                if (ipsw == null) {
                    download(part);
                } else {
                    try (InputStream in = getContentResolver().openInputStream(ipsw)) {
                        if (in == null) throw new IOException("cannot open the file");
                        AppleDisk.build(in, part);
                    }
                }
            } catch (IOException | SecurityException e) {
                Log.e(TAG, "cannot install Apple firmware", e);
                if (e instanceof EOFException) error = getString(R.string.incomplete);
                else if (e instanceof UnknownHostException) error = getString(R.string.offline);
                else error = e.getMessage() != null ? e.getMessage() : e.toString();
            }
            File disk = part;
            String message = error;
            main.post(() -> finish(disk, message));
        }

        private void download(File part) throws IOException {
            HttpURLConnection connection = (HttpURLConnection) new URL(APPLE_URL).openConnection();
            connection.setConnectTimeout(20000);
            connection.setReadTimeout(20000);
            try {
                if (connection.getResponseCode() != HttpURLConnection.HTTP_OK)
                    throw new IOException("Apple's server answered " + connection.getResponseCode());
                MessageDigest digest = MessageDigest.getInstance("SHA-256");
                try (InputStream in = new DigestInputStream(cancellable(connection.getInputStream()), digest)) {
                    AppleDisk.build(in, part);
                    byte[] rest = new byte[1 << 16];
                    while (in.read(rest) >= 0) { }
                }
                StringBuilder sum = new StringBuilder();
                for (byte b : digest.digest()) sum.append(String.format("%02x", b));
                if (!sum.toString().equals(APPLE_SHA256)) throw new IOException("the download is damaged");
            } catch (NoSuchAlgorithmException e) {
                throw new IOException(e);
            } finally {
                connection.disconnect();
            }
        }

        private InputStream cancellable(InputStream in) {
            return new java.io.FilterInputStream(in) {
                @Override
                public int read(byte[] buffer, int from, int count) throws IOException {
                    if (cancelled || destroyed) throw new IOException("cancelled");
                    return super.read(buffer, from, count);
                }
            };
        }

        // Replaces the disk here because Cancel is also handled on the main thread.
        private void finish(File disk, String error) {
            install = null;
            if (error == null && !cancelled && !destroyed && !disk.renameTo(file(APPLE_INSTALLED)))
                error = "cannot save the disk";
            if (disk != null) disk.delete();
            if (destroyed) return;
            dialog.dismiss();
            if (cancelled) return;
            if (error == null) restartEmulator(true);
            else Toast.makeText(MainActivity.this, getString(R.string.install_failed, error),
                    Toast.LENGTH_LONG).show();
        }
    }

    private static int freePort() throws IOException {
        try (ServerSocket socket = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))) {
            return socket.getLocalPort();
        }
    }

    private File extract(String name) throws IOException {
        File out = new File(getFilesDir(), name);
        if (out.exists() && out.lastModified() >= installedAt()) return out;
        File part = new File(getFilesDir(), name + ".part");
        try (InputStream in = getAssets().open(name); OutputStream os = new FileOutputStream(part)) {
            byte[] buffer = new byte[1 << 16];
            for (int n; (n = in.read(buffer)) > 0; ) os.write(buffer, 0, n);
        }
        if (!part.renameTo(out)) throw new IOException("cannot write " + out);
        return out;
    }

    private long installedAt() throws IOException {
        try {
            return getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime;
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {
            throw new IOException(e);
        }
    }

    private boolean emulatorAlive() {
        return emulator != null && emulator.isAlive();
    }

    private void signal(int signal) {
        if (!emulatorAlive()) return;
        // java.lang.Process has no pid() before API 33, but prints "Process[pid=N, ...]".
        Matcher pid = Pattern.compile("pid=(\\d+)").matcher(emulator.toString());
        if (pid.find()) android.os.Process.sendSignal(Integer.parseInt(pid.group(1)), signal);
    }

    private void stopEmulator() {
        if (!emulatorAlive()) return;
        signal(SIGCONT);
        emulator.destroy();
        try {
            // SIGTERM makes the emulator write its disk image before exiting.
            emulator.waitFor(3, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        visible = true;
        signal(SIGCONT);
        web.onResume();
    }

    @Override
    protected void onStop() {
        visible = false;
        web.onPause();
        // Saves the disk, then idles: Android may kill a background app without onDestroy.
        signal(SIGTSTP);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        destroyed = true;
        if (install != null) install.dialog.dismiss();
        if (addMusic != null) addMusic.dialog.dismiss();
        stopEmulator();
        web.destroy();
        super.onDestroy();
    }
}
