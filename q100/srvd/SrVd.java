import android.content.Context;
import android.content.ContextWrapper;
import android.graphics.PixelFormat;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.view.Surface;

import java.io.OutputStream;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * SrVd - headless SR frame source for the Q100 instrument bridge.
 *
 * Runs as root via:  app_process -Djava.class.path=/data/local/tmp/srvd.dex /system/bin SrVd [opts]
 *
 * Creates a VirtualDisplay (Android 9 DisplayManagerGlobal.createVirtualDisplay via reflection),
 * moves com.dji.autoivi/.ui.AutoActivity onto it (`am start --display <id>`), so autoivi keeps
 * rendering SR off-screen while the headunit screen stays free. Frames are served on
 * 127.0.0.1:<port> to q100_host --srvd:
 *   header: magic 0x53525631 ("SRV1"), u32 w, u32 h, u32 seq  (little endian)
 *   body:   w*h*4 bytes RGBA_8888
 */
public class SrVd {
    static int W = 640, H = 1080, DPI = 160, PORT = 9998;
    static int FPS_LIMIT = 12;
    static volatile byte[] latest;
    static volatile ImageReader sReader;   // keep strong ref: otherwise GC finalizes it -> BufferQueue abandoned
    static volatile Surface sSurface;
    static volatile int seq = 0;
    static final Object lock = new Object();
    static int clients = 0;

    static void log(String s) { System.out.println("[SRVD] " + s); System.out.flush(); }

    static Context getContext() {
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object th = at.getMethod("currentActivityThread").invoke(null);
            log("currentActivityThread=" + th);
            if (th == null) {
                th = at.getMethod("systemMain").invoke(null);
                log("systemMain=" + th);
            }
            if (th != null) {
                Object c = at.getMethod("getSystemContext").invoke(th);
                log("getSystemContext=" + c);
                if (c != null) return (Context) c;
                Object app = at.getMethod("getApplication").invoke(th);
                log("getApplication=" + app);
                if (app != null) return (Context) app;
            }
        } catch (Throwable t) {
            log("getContext fail: " + t);
            Throwable c = t;
            while (c != null) { log("  cause: " + c); c = c.getCause(); }
        }
        log("fallback to FakeCtx");
        return new FakeCtx();
    }

    static class FakeCtx extends ContextWrapper {
        FakeCtx() { super(null); }
        @Override public String getPackageName() { return "android"; }
    }

    public static void main(String[] args) throws Exception {
        String comp = "com.dji.autoivi/.ui.AutoActivity";
        boolean launch = true;
        for (int i = 0; i < args.length; i++) {
            if (args[i].equals("--w") && i + 1 < args.length) W = Integer.parseInt(args[++i]);
            else if (args[i].equals("--h") && i + 1 < args.length) H = Integer.parseInt(args[++i]);
            else if (args[i].equals("--dpi") && i + 1 < args.length) DPI = Integer.parseInt(args[++i]);
            else if (args[i].equals("--port") && i + 1 < args.length) PORT = Integer.parseInt(args[++i]);
            else if (args[i].equals("--fps") && i + 1 < args.length) FPS_LIMIT = Integer.parseInt(args[++i]);
            else if (args[i].equals("--comp") && i + 1 < args.length) comp = args[++i];
            else if (args[i].equals("--no-launch")) launch = false;
        }
        log("start w=" + W + " h=" + H + " dpi=" + DPI + " port=" + PORT + " fps=" + FPS_LIMIT);

        // DMS validatePackageName(): packageName must be one of the calling uid's packages.
        // uid 1000 (system) owns "android" (and com.dji.autoivi) on this head unit.
        try {
            Class<?> proc = Class.forName("android.os.Process");
            proc.getMethod("setUid", int.class).invoke(null, 1000);
            log("setUid(1000) ok, uid=" + proc.getMethod("myUid").invoke(null));
        } catch (Throwable t) {
            log("setUid fail: " + t);
        }

        HandlerThread ht = new HandlerThread("srvd");
        ht.start();
        Handler handler = new Handler(ht.getLooper());

        final ImageReader reader = ImageReader.newInstance(W, H, PixelFormat.RGBA_8888, 3);
        Surface surface = reader.getSurface();
        sReader = reader; sSurface = surface;

        Class<?> dmg = Class.forName("android.hardware.display.DisplayManagerGlobal");
        Object g = dmg.getMethod("getInstance").invoke(null);
        Method create = null;
        for (Method m : dmg.getMethods()) {
            if (m.getName().equals("createVirtualDisplay")) {
                StringBuilder sb = new StringBuilder();
                for (Class<?> c : m.getParameterTypes()) sb.append(c.getSimpleName()).append(',');
                log("cand(" + m.getParameterTypes().length + "): " + sb);
                if (create == null || m.getParameterTypes().length > create.getParameterTypes().length) create = m;
            }
        }
        if (create == null) throw new RuntimeException("createVirtualDisplay not found");
        Class<?>[] pt = create.getParameterTypes();
        int n = pt.length;
        log("createVirtualDisplay params=" + n);
        Context ctx = getContext();
        log("context=" + ctx);
        Object[] a = new Object[n];
        int intIdx = 0, strIdx = 0;
        for (int i = 0; i < n; i++) {
            Class<?> c = pt[i];
            if (c == Context.class) a[i] = ctx;
            else if (c == String.class) { a[i] = (strIdx == 0) ? "srvd" : null; strIdx++; }
            else if (c == int.class) {
                if (intIdx == 0) a[i] = W; else if (intIdx == 1) a[i] = H;
                else if (intIdx == 2) a[i] = DPI; else a[i] = 0;
                intIdx++;
            } else if (c == Surface.class) a[i] = surface;
            else a[i] = null;
            log("  arg[" + i + "] " + c.getSimpleName() + " = " + a[i]);
        }
        Object vd = create.invoke(g, a);
        int displayId = ((VirtualDisplay) vd).getDisplay().getDisplayId();
        log("virtual display created id=" + displayId);

        reader.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
            long lastMs = 0;
            public void onImageAvailable(ImageReader r) {
                Image img = null;
                try { img = r.acquireLatestImage(); } catch (Throwable t) { }
                if (img == null) return;
                try {
                    long now = System.currentTimeMillis();
                    if (now - lastMs < 1000 / Math.max(1, FPS_LIMIT)) return;
                    lastMs = now;
                    Image.Plane p = img.getPlanes()[0];
                    ByteBuffer buf = p.getBuffer();
                    int rs = p.getRowStride(), ps = p.getPixelStride();
                    byte[] out = new byte[W * H * 4];
                    if (rs == W * 4 && ps == 4) {
                        buf.rewind();
                        buf.get(out, 0, out.length);
                    } else {
                        for (int y = 0; y < H; y++) {
                            int off = y * rs;
                            if (ps == 4) {
                                buf.position(off);
                                buf.get(out, y * W * 4, W * 4);
                            } else {
                                for (int x = 0; x < W; x++) {
                                    int s = off + x * ps, d = (y * W + x) * 4;
                                    out[d] = buf.get(s); out[d + 1] = buf.get(s + 1);
                                    out[d + 2] = buf.get(s + 2); out[d + 3] = buf.get(s + 3);
                                }
                            }
                        }
                    }
                    synchronized (lock) { latest = out; seq++; lock.notifyAll(); }
                } catch (Throwable t) {
                    log("frame err " + t);
                } finally { img.close(); }
            }
        }, handler);

        if (launch) {
            String cmd = "/system/bin/am start --display " + displayId + " -n " + comp;
            log("launch: " + cmd);
            Process pr = Runtime.getRuntime().exec(new String[] { "/system/bin/sh", "-c", cmd });
            java.io.BufferedReader br = new java.io.BufferedReader(new java.io.InputStreamReader(pr.getInputStream()));
            String l;
            while ((l = br.readLine()) != null) log("am: " + l);
            pr.waitFor();
        }

        ServerSocket ss = new ServerSocket(PORT, 4, InetAddress.getByName("127.0.0.1"));
        log("listening 127.0.0.1:" + PORT);
        while (true) {
            final Socket s = ss.accept();
            clients++;
            log("client #" + clients + " connected");
            Thread t = new Thread(new Runnable() {
                public void run() {
                    try {
                        s.setTcpNoDelay(true);
                        OutputStream os = s.getOutputStream();
                        int mySeq = -1;
                        while (true) {
                            byte[] data = null; int sq = 0;
                            synchronized (lock) {
                                while (seq == mySeq) lock.wait(1000);
                                if (seq == mySeq) continue;
                                mySeq = seq; sq = seq; data = latest;
                            }
                            if (data == null) continue;
                            ByteBuffer hdr = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
                            hdr.putInt(0x53525631).putInt(W).putInt(H).putInt(sq);
                            os.write(hdr.array());
                            os.write(data);
                            os.flush();
                        }
                    } catch (Throwable t) {
                        log("client closed: " + t);
                    }
                }
            });
            t.setDaemon(true);
            t.start();
        }
    }
}