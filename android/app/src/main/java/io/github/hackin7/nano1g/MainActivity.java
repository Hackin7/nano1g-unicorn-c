package io.github.hackin7.nano1g;

import android.app.Activity;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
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
    private static final Object DISK_LOCK = new Object();
    private static final int SIGCONT = 18;
    private static final int SIGTSTP = 20;

    private final Handler main = new Handler(Looper.getMainLooper());
    private WebView web;
    private String url;
    private Process emulator;
    private boolean visible;
    private volatile boolean destroyed;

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
        setContentView(web);
        new Thread(this::startEmulator, "emulator").start();
    }

    private void startEmulator() {
        // A closing activity's emulator may still be saving the disk this one is about to load.
        synchronized (DISK_LOCK) {
            if (!destroyed) runEmulator();
        }
    }

    private void runEmulator() {
        try {
            // Left behind if Android killed the emulator during a save.
            File[] partial = getFilesDir().listFiles((dir, name) -> name.startsWith(SAVED_DISK + ".part"));
            if (partial != null) for (File file : partial) file.delete();
            File firmware = extract(FIRMWARE);
            File seed = extract(DISK);
            File saved = new File(getFilesDir(), SAVED_DISK);
            File disk = saved.length() == seed.length() ? saved : seed;
            int port = freePort();
            ProcessBuilder builder = new ProcessBuilder(
                    getApplicationInfo().nativeLibraryDir + "/libnano1g.so",
                    "--run", "rockbox", "--run-forever",
                    "--disk-out", saved.getPath(),
                    "--web", Integer.toString(port));
            Map<String, String> env = builder.environment();
            env.put("NANO1G_ROCKBOX_FIRMWARE", firmware.getPath());
            env.put("NANO1G_ROCKBOX_DISK", disk.getPath());
            builder.directory(getFilesDir());
            builder.redirectErrorStream(true);
            Process process = builder.start();
            main.post(() -> onStarted(process, port));
            try (BufferedReader out = new BufferedReader(new InputStreamReader(process.getInputStream()))) {
                for (String line; (line = out.readLine()) != null; ) Log.i(TAG, line);
            } finally {
                waitForExit(process);
            }
            Log.i(TAG, "emulator exited");
        } catch (IOException e) {
            // Stopping the emulator closes the pipe this thread is reading.
            if (destroyed) return;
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

    private void onStarted(Process process, int port) {
        emulator = process;
        if (destroyed) {
            stopEmulator();
            return;
        }
        if (!visible) signal(SIGTSTP);
        url = "http://127.0.0.1:" + port + "/";
        web.loadUrl(url);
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
        stopEmulator();
        web.destroy();
        super.onDestroy();
    }
}
