package com.rubymatrix.xionanything;

import android.Manifest;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.Settings;
import android.widget.Toast;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BlurMaskFilter;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.LightingColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.Shader;
import android.graphics.Typeface;
import android.os.Bundle;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;

import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.util.Base64;
import android.util.Log;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.security.KeyStore;
import java.util.ArrayList;
import java.util.Arrays;

import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLControllerManager;

/* The app's activity: SDL runs libmain.so (platforms/android/android_main.c) with the arguments from
 * getArguments(). Over the game's surface, Overlay draws the touch controls host/touch.c lays out
 * (through platforms/android/android_overlay.c) and the wallpaper beside the game; touches go through it to SDL.
 * The intent's gfx_test extra runs the offscreen graphics fixture instead of the game. */
public final class GameActivity extends SDLActivity {
    private Overlay overlay;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (mBrokenLibraries || mLayout == null)
            return;
        overlay = new Overlay(this);
        mLayout.addView(overlay,
                new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    // platforms/android/android_overlay.c, from the game's thread or the UI thread
    public void setTouchShapes(float[] shapes, String labels) {
        if (overlay != null)
            overlay.setShapes(shapes, labels.split("\n", -1));
    }

    public void setWallpaper(int[] argb, int w, int h) {
        if (overlay != null)
            overlay.setWallpaper(argb == null ? null : Bitmap.createBitmap(argb, w, h, Bitmap.Config.ARGB_8888));
    }

    public void setPresentRect(int x, int y, int w, int h) {
        if (overlay != null)
            overlay.setPresentRect(new Rect(x, y, x + w, y + h));
    }

    /* A controller's sticks and hats, to SDL before any view. SDL takes them only in its surface's
     * listener, from a view with the focus and an event whose source is exactly SOURCE_JOYSTICK; one
     * it misses (a handheld's built-in controller, as the AYN Thor's) is left unhandled, and Android
     * makes the left stick d-pad keys of it and drops the right one. */
    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event) {
        if (!mBrokenLibraries && event.isFromSource(InputDevice.SOURCE_CLASS_JOYSTICK)
                && SDLControllerManager.isDeviceSDLJoystick(event.getDeviceId()))
            return SDLControllerManager.handleJoystickMotionEvent(event);
        return super.dispatchGenericMotionEvent(event);
    }

    /* Back that SDL did not take as a key (SDL_ANDROID_TRAP_BACK_BUTTON): Escape, as touch.c makes of it */
    @Override
    public void onBackPressed() {
        if (mBrokenLibraries) {
            super.onBackPressed();
            return;
        }
        SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_ESCAPE);
        if (overlay != null)
            overlay.postDelayed(new Runnable() {
                @Override
                public void run() {
                    SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_ESCAPE);
                }
            }, 80);
    }

    /* What host/touch.c asks for, drawn as the Metal back end draws it on iOS (gfx_metal.m touch_fs):
     * dark glass, lighter at the top, a light rim and a soft shadow, with a symbol or a label. The
     * shapes are in the surface's pixels, which this view's are. Not focusable, and not clickable:
     * every touch is the surface's. */
    static final class Overlay extends View {
        // gfx.h's GFX_TOUCH_* and GFX_SYM_*
        static final int BACK = 0, BUTTON = 1, PILL = 2, RING = 3, KNOB = 4;
        static final int CROSS = 1, CIRCLE = 2, SQUARE = 3, TRIANGLE = 4, UP = 5, DOWN = 6, LEFT = 7, RIGHT = 8,
                PAD = 9, LOCK = 10, UNLOCK = 11;

        private float[] shapes = new float[0];
        private String[] labels = new String[0];
        private Bitmap wallpaper;
        private Rect presentRect;
        private final Paint fill = new Paint(Paint.ANTI_ALIAS_FLAG), line = new Paint(Paint.ANTI_ALIAS_FLAG),
                text = new Paint(Paint.ANTI_ALIAS_FLAG), image = new Paint(Paint.FILTER_BITMAP_FLAG);
        private final Path path = new Path();
        private final RectF box = new RectF(), arc = new RectF();
        private BlurMaskFilter shadow;
        private float shadowRadius;

        Overlay(Context context) {
            super(context);
            setFocusable(false);
            setClickable(false);
            setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
            setWillNotDraw(false);
            line.setStyle(Paint.Style.STROKE);
            line.setStrokeCap(Paint.Cap.ROUND);
            line.setStrokeJoin(Paint.Join.ROUND);
            text.setTypeface(Typeface.DEFAULT_BOLD);
            text.setTextAlign(Paint.Align.CENTER);
            text.setColor(Color.WHITE);
            image.setColorFilter(new LightingColorFilter(0xFFB3B3B3, 0)); // dimmed to 0.7
        }

        synchronized void setShapes(float[] s, String[] l) {
            shapes = s;
            labels = l;
            postInvalidateOnAnimation();
        }

        synchronized void setWallpaper(Bitmap b) {
            wallpaper = b;
            postInvalidateOnAnimation();
        }

        synchronized void setPresentRect(Rect r) {
            presentRect = r;
            postInvalidateOnAnimation();
        }

        private static int rgb(float r, float g, float b, float a) {
            return Color.argb(Math.round(Math.max(0, Math.min(1, a)) * 255), Math.round(r * 255), Math.round(g * 255),
                    Math.round(b * 255));
        }

        @Override
        protected void onDraw(Canvas canvas) {
            float[] s;
            String[] l;
            Bitmap wall;
            Rect rect;
            synchronized (this) {
                s = shapes;
                l = labels;
                wall = wallpaper;
                rect = presentRect;
            }
            if (wall != null && rect != null && !rect.isEmpty())
                drawWallpaper(canvas, wall, rect);
            for (int i = 0; i + 8 <= s.length; i += 8)
                drawShape(canvas, s[i], s[i + 1], s[i + 2], s[i + 3], (int) s[i + 4], (int) s[i + 5], s[i + 6] != 0,
                        s[i + 7], i / 8 < l.length ? l[i / 8] : "");
        }

        /* the picture over the whole view, cropped to fill it, dimmed; not over the game */
        private void drawWallpaper(Canvas canvas, Bitmap wall, Rect rect) {
            int w = getWidth(), h = getHeight();
            if (w <= 0 || h <= 0)
                return;
            float view = (float) w / h, pic = (float) wall.getWidth() / wall.getHeight();
            Rect src;
            if (pic > view) { // wider than the screen: its middle across
                int sw = Math.round(wall.getHeight() * view);
                src = new Rect((wall.getWidth() - sw) / 2, 0, (wall.getWidth() + sw) / 2, wall.getHeight());
            } else {
                int sh = Math.round(wall.getWidth() / view);
                src = new Rect(0, (wall.getHeight() - sh) / 2, wall.getWidth(), (wall.getHeight() + sh) / 2);
            }
            canvas.save();
            canvas.clipOutRect(rect);
            canvas.drawBitmap(wall, src, new Rect(0, 0, w, h), image);
            canvas.restore();
        }

        private void body(float x, float y, float hw, float hh, int kind) {
            path.reset();
            if (kind == PILL) {
                box.set(x - hw, y - hh, x + hw, y + hh);
                path.addRoundRect(box, hh, hh, Path.Direction.CW);
            } else
                path.addCircle(x, y, hw, Path.Direction.CW);
        }

        private void drawShape(Canvas canvas, float x, float y, float hw, float hh, int kind, int sym, boolean pressed,
                float alpha, String label) {
            if (kind != PILL)
                hh = hw;
            float r = Math.min(hw, hh);
            body(x, y, hw, hh, kind);
            // the shadow, a little below
            fill.setShader(null);
            fill.setColor(rgb(0, 0, 0, 0.3f * alpha));
            canvas.save();
            canvas.translate(0, r * 0.06f);
            float blur = Math.max(1, Math.round(r * 0.15f));
            if (blur != shadowRadius) {
                shadowRadius = blur;
                shadow = new BlurMaskFilter(blur, BlurMaskFilter.Blur.OUTER);
            }
            fill.setMaskFilter(shadow);
            canvas.drawPath(path, fill);
            fill.setMaskFilter(null);
            canvas.restore();
            // the glass
            float a = 0.6f, top0 = 0.30f, top1 = 0.33f, bot0 = 0.11f, bot1 = 0.13f, rim = 0.35f;
            int light, dark;
            if (kind == RING) {
                light = dark = rgb(0.1f, 0.1f, 0.1f, 0.22f * alpha);
                rim = 0.56f;
            } else if (kind == KNOB) {
                light = rgb(0.85f, 0.85f, 0.85f, 0.85f * alpha);
                dark = rgb(0.6f, 0.6f, 0.6f, 0.85f * alpha);
            } else {
                if (pressed) {
                    a = 0.8f;
                    top0 = top0 + (0.75f - top0) * 0.45f;
                    top1 = top1 + (0.75f - top1) * 0.45f;
                    bot0 = bot0 + (0.75f - bot0) * 0.45f;
                    bot1 = bot1 + (0.75f - bot1) * 0.45f;
                }
                light = rgb(top0, top0, top1, a * alpha);
                dark = rgb(bot0, bot0, bot1, a * alpha);
            }
            fill.setShader(new LinearGradient(0, y - hh, 0, y + hh, light, dark, Shader.TileMode.CLAMP));
            canvas.drawPath(path, fill);
            fill.setShader(null);
            // the rim
            line.setStrokeWidth(Math.max(1.5f, r * 0.04f));
            line.setColor(rgb(1, 1, 1, rim * alpha));
            float inset = line.getStrokeWidth() * 0.5f;
            body(x, y, hw - inset, hh - inset, kind);
            canvas.drawPath(path, line);
            // the symbol or the label
            float ink = 0.97f * alpha;
            if (kind == BACK)
                chevron(canvas, x, y, r, ink);
            else if (sym != 0)
                symbol(canvas, x, y, r, sym, ink);
            else if (label != null && !label.isEmpty()) {
                float lw = kind == PILL ? hw * 1.5f : r * 1.7f, lh = lw * 0.375f;
                text.setTextSize(lh * 0.8f);
                float tw = text.measureText(label);
                if (tw > lw)
                    text.setTextSize(lh * 0.8f * lw / tw);
                text.setColor(rgb(1, 1, 1, ink));
                Paint.FontMetrics m = text.getFontMetrics();
                canvas.drawText(label, x, y - (m.ascent + m.descent) * 0.5f, text);
            }
        }

        private void chevron(Canvas canvas, float x, float y, float r, float ink) {
            line.setStrokeWidth(r * 0.13f);
            line.setColor(rgb(1, 1, 1, ink));
            path.reset();
            path.moveTo(x + 0.08f * r, y - 0.34f * r);
            path.lineTo(x - 0.26f * r, y);
            path.lineTo(x + 0.08f * r, y + 0.34f * r);
            canvas.drawPath(path, line);
        }

        // an equilateral triangle, centre (x, y), half a side h, pointing (dx, dy)
        private void triangle(float x, float y, float h, float dx, float dy) {
            float k = (float) Math.sqrt(3.0);
            float tipx = x + dx * h * 2 / k, tipy = y + dy * h * 2 / k; // the apex, 2/3 of the height out
            float bx = x - dx * h / k, by = y - dy * h / k; // the base's middle
            path.reset();
            path.moveTo(tipx, tipy);
            path.lineTo(bx - dy * h, by + dx * h);
            path.lineTo(bx + dy * h, by - dx * h);
            path.close();
        }

        private void symbol(Canvas canvas, float x, float y, float r, int sym, float ink) {
            line.setStrokeWidth(r * 0.15f);
            fill.setShader(null);
            if (sym == CROSS) {
                line.setColor(rgb(0.49f, 0.70f, 0.95f, ink));
                float d = 0.32f * r;
                canvas.drawLine(x - d, y - d, x + d, y + d, line);
                canvas.drawLine(x - d, y + d, x + d, y - d, line);
            } else if (sym == CIRCLE) {
                line.setColor(rgb(1.0f, 0.45f, 0.45f, ink));
                canvas.drawCircle(x, y, 0.34f * r, line);
            } else if (sym == SQUARE) {
                line.setColor(rgb(0.93f, 0.62f, 0.86f, ink));
                line.setStrokeWidth(r * 0.14f);
                float d = 0.29f * r;
                canvas.drawRect(x - d, y - d, x + d, y + d, line);
            } else if (sym == TRIANGLE) {
                line.setColor(rgb(0.30f, 0.90f, 0.66f, ink));
                line.setStrokeWidth(r * 0.14f);
                triangle(x, y + 0.06f * r, 0.36f * r, 0, -1);
                canvas.drawPath(path, line);
            } else if (sym >= UP && sym <= RIGHT) {
                fill.setColor(rgb(1, 1, 1, ink));
                triangle(x, y, 0.3f * r, sym == LEFT ? -1 : sym == RIGHT ? 1 : 0, sym == UP ? -1 : sym == DOWN ? 1 : 0);
                canvas.drawPath(path, fill);
            } else if (sym == PAD) {
                fill.setColor(rgb(1, 1, 1, ink));
                box.set(x - 0.42f * r, y - 0.24f * r, x + 0.42f * r, y + 0.20f * r);
                canvas.drawRoundRect(box, 0.12f * r, 0.12f * r, fill);
                canvas.drawCircle(x - 0.33f * r, y + 0.12f * r, 0.17f * r, fill);
                canvas.drawCircle(x + 0.33f * r, y + 0.12f * r, 0.17f * r, fill);
                fill.setColor(rgb(0.2f, 0.2f, 0.22f, ink)); // the D-pad and two buttons, cut out
                canvas.drawRect(x - 0.37f * r, y - 0.052f * r, x - 0.17f * r, y + 0.012f * r, fill);
                canvas.drawRect(x - 0.302f * r, y - 0.12f * r, x - 0.238f * r, y + 0.08f * r, fill);
                canvas.drawCircle(x + 0.24f * r, y - 0.07f * r, 0.045f * r, fill);
                canvas.drawCircle(x + 0.33f * r, y + 0.02f * r, 0.045f * r, fill);
            } else if (sym == LOCK || sym == UNLOCK) {
                fill.setColor(rgb(1, 1, 1, ink));
                box.set(x - 0.28f * r, y - 0.06f * r, x + 0.28f * r, y + 0.34f * r);
                canvas.drawRoundRect(box, 0.05f * r, 0.05f * r, fill);
                line.setColor(rgb(1, 1, 1, ink));
                line.setStrokeWidth(0.12f * r);
                // the shackle: an arch over two legs, lifted and to the right when open
                float cx = x + (sym == LOCK ? 0 : 0.12f * r), cy = y + (sym == LOCK ? -0.1f * r : -0.22f * r);
                path.reset();
                path.moveTo(cx - 0.18f * r, cy + 0.14f * r);
                path.lineTo(cx - 0.18f * r, cy);
                arc.set(cx - 0.18f * r, cy - 0.18f * r, cx + 0.18f * r, cy + 0.18f * r);
                path.arcTo(arc, 180, 180);
                path.lineTo(cx + 0.18f * r, cy + 0.14f * r);
                canvas.drawPath(path, line);
            }
        }
    }

    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL3", "main"};
    }

    /* SDL finds SDL_main with dlsym in this library and the ones it needs. host/android_main.c names
     * the game build's addresses, so a phone-built game has it in libgame.so (which needs libmain.so). */
    @Override
    protected String getMainSharedObject() {
        File game = BuildActivity.gameLibrary(getFilesDir());
        return game.isFile() ? game.getAbsolutePath() : super.getMainSharedObject();
    }

    /* A game built on this phone (BuildActivity) is libgame.so in this app's files, and libmain.so
     * (the host) is built without it. libgame.so needs libmain.so, whose game symbols it holds: loading
     * libgame.so first loads libmain.so as its dependency, in one group, so each resolves the other's.
     * SDL's own load of libmain.so then finds it loaded. Without libgame.so, libmain.so has the game. */
    @Override
    public void loadLibraries() {
        // The launcher's environment for the game (its sign-in: FFXI_PASSWORD,
        // FFXI_LSB_SESSION, as host64 has them on a PC), set before the game's
        // code runs. This activity runs in the game's own process
        // (android:process), so the values go no further.
        String[] env = getIntent().getStringArrayExtra(EXTRA_ENV);
        for (String pair : env == null ? new String[0] : env) {
            int eq = pair.indexOf('=');
            if (eq > 0) {
                try {
                    android.system.Os.setenv(pair.substring(0, eq), pair.substring(eq + 1), true);
                } catch (android.system.ErrnoException e) {
                    Log.w("xi", "could not set " + pair.substring(0, eq));
                }
            }
        }
        File game = BuildActivity.gameLibrary(getFilesDir());
        System.loadLibrary("SDL3");
        if (game.isFile())
            System.load(game.getAbsolutePath());
        System.loadLibrary("main");
    }

    /* The folder the launcher's phone page put the game in when the player chose one (its Game Location:
     * internal storage or an SD card, outside this app's own files, so it outlives the app and file
     * managers see it): game-dir.txt in this app's files, one line, the folder holding "FINAL FANTASY
     * XI" and "PlayOnlineViewer". null: none chosen, the game is in this app's files. */
    private static File chosenGameDir(File base) {
        File note = new File(base, "game-dir.txt");
        if (!note.isFile())
            return null;
        try (BufferedReader in = new BufferedReader(new FileReader(note))) {
            String line = in.readLine();
            return line == null || line.trim().isEmpty() ? null : new File(line.trim());
        } catch (IOException e) {
            return null;
        }
    }

    private boolean canReadAnywhere() {
        if (Build.VERSION.SDK_INT >= 30)
            return Environment.isExternalStorageManager();
        return checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    /* From the game's thread (getArguments): a game folder outside this app's files needs All files access
     * (Android 11+) or the storage permission (before it). Asked for once on the UI thread - the Settings
     * switch for this app, or the permission dialog - and waited for here, so the game starts with it. */
    private void waitForStorageAccess() {
        if (canReadAnywhere())
            return;
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                Toast.makeText(GameActivity.this, "Allow All files access so XI on Anything can read the game in the folder you chose.",
                        Toast.LENGTH_LONG).show();
                if (Build.VERSION.SDK_INT >= 30) {
                    try {
                        startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                                Uri.parse("package:" + getPackageName())));
                    } catch (RuntimeException e) { // a device without that screen: the list of all apps
                        startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                    }
                } else
                    requestPermissions(new String[] {Manifest.permission.READ_EXTERNAL_STORAGE,
                            Manifest.permission.WRITE_EXTERNAL_STORAGE}, 1);
            }
        });
        while (!canReadAnywhere()) {
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                return;
            }
        }
        Log.i("xi", "storage access granted");
    }

    /* The arguments an app that starts the game (the launcher) adds to the default command line: a
     * String[] extra on the intent that starts BuildActivity, which hands it on. */
    public static final String EXTRA_ARGS = "com.rubymatrix.xionanything.ARGS";
    /* And its environment for the game: a String[] of NAME=value. */
    public static final String EXTRA_ENV = "com.rubymatrix.xionanything.ENV";

    // run.args (one argument per line) replaces the default command line
    // below. The game is the "FINAL FANTASY XI" folder (with the PlayOnline
    // viewer beside it) that the launcher's phone page copies here or into
    // the folder it chose (game-dir.txt), else an older setup's "game". The
    // base registry is the APK's own. No --server: the sign-in screen's
    // server (or an account the launcher sent) is used.
    @Override
    protected String[] getArguments() {
        File base = getExternalFilesDir(null);
        File data = new File(base, "data");
        data.mkdirs();
        if (getIntent().getBooleanExtra("gfx_test", false))
            return new String[] {"--data-dir", data.getPath(), "--android-gfx-test"};
        File plan = new File(base, "run.args");
        if (plan.isFile()) {
            ArrayList<String> args = new ArrayList<>();
            try (BufferedReader in = new BufferedReader(new FileReader(plan))) {
                String line;
                while ((line = in.readLine()) != null)
                    if (!line.isEmpty())
                        args.add(line);
                return args.toArray(new String[0]);
            } catch (IOException e) {
                throw new IllegalStateException(e);
            }
        }
        File game = new File(base, "FINAL FANTASY XI");
        File chosen = chosenGameDir(base);
        if (chosen != null) {
            waitForStorageAccess();
            game = new File(chosen, "FINAL FANTASY XI");
        } else if (!game.isDirectory())
            game = new File(base, "game");
        File reg = new File(getFilesDir(), "ffxi.reg");
        try (InputStream in = getAssets().open("ffxi.reg"); OutputStream out = new FileOutputStream(reg)) {
            byte[] buf = new byte[8192];
            for (int n; (n = in.read(buf)) > 0;)
                out.write(buf, 0, n);
        } catch (IOException e) {
            reg = new File(base, "ffxi.reg"); // a build without the asset: one put there by hand
        }
        ArrayList<String> args = new ArrayList<>(Arrays.asList("--game", game.getPath(), "--data-dir", data.getPath(),
                "--reg", reg.getPath(), "--reg-overlay", new File(data, "settings.reg").getPath(), "--user-dir",
                new File(data, "USER").getPath(), "--aspect", "off"));
        // the launcher's, when it started the game (an account's server and options), after these
        String[] extra = getIntent().getStringArrayExtra(EXTRA_ARGS);
        if (extra != null)
            args.addAll(Arrays.asList(extra));
        return args.toArray(new String[0]);
    }

    /* Saved sign-in passwords (host/signin/keychain.c, from any thread): each one encrypted with an AES key
     * that the Android Keystore makes and keeps (it never leaves the Keystore, and with a secure lock
     * screen it is in the device's hardware), the ciphertext in this app's private preferences. No
     * password is written anywhere in the clear. Keys are the sign-in's ("lsb:server:user"). */
    private static final String KEY_ALIAS = "xi-signin";

    private static SecretKey keychainKey() throws Exception {
        KeyStore ks = KeyStore.getInstance("AndroidKeyStore");
        ks.load(null);
        if (ks.containsAlias(KEY_ALIAS))
            return ((KeyStore.SecretKeyEntry) ks.getEntry(KEY_ALIAS, null)).getSecretKey();
        KeyGenerator gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore");
        gen.init(new KeyGenParameterSpec.Builder(KEY_ALIAS, KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build());
        return gen.generateKey();
    }

    private SharedPreferences keychainStore() {
        return getSharedPreferences("keychain", MODE_PRIVATE);
    }

    // the entry's name: the key, as a Base64 that preferences' XML keeps as it is
    private static String keychainEntry(String key) {
        return Base64.encodeToString(key.getBytes(StandardCharsets.UTF_8), Base64.NO_WRAP | Base64.URL_SAFE);
    }

    public synchronized boolean keychainSet(String key, byte[] password) {
        try {
            Cipher c = Cipher.getInstance("AES/GCM/NoPadding");
            c.init(Cipher.ENCRYPT_MODE, keychainKey());
            byte[] iv = c.getIV(), sealed = c.doFinal(password);
            byte[] blob = new byte[1 + iv.length + sealed.length];
            blob[0] = (byte) iv.length;
            System.arraycopy(iv, 0, blob, 1, iv.length);
            System.arraycopy(sealed, 0, blob, 1 + iv.length, sealed.length);
            return keychainStore().edit().putString(keychainEntry(key), Base64.encodeToString(blob, Base64.NO_WRAP)).commit();
        } catch (Exception e) {
            Log.w("XI", "keychain: not saved: " + e);
            return false;
        } finally {
            Arrays.fill(password, (byte) 0);
        }
    }

    public synchronized byte[] keychainGet(String key) {
        String text = keychainStore().getString(keychainEntry(key), null);
        if (text == null)
            return null;
        try {
            byte[] blob = Base64.decode(text, Base64.NO_WRAP);
            int n = blob[0];
            Cipher c = Cipher.getInstance("AES/GCM/NoPadding");
            c.init(Cipher.DECRYPT_MODE, keychainKey(), new GCMParameterSpec(128, blob, 1, n));
            return c.doFinal(blob, 1 + n, blob.length - 1 - n);
        } catch (Exception e) {
            Log.w("XI", "keychain: unreadable: " + e); // the Keystore's key gone (a restored backup, say)
            return null;
        }
    }

    public synchronized void keychainDelete(String key) {
        keychainStore().edit().remove(keychainEntry(key)).commit();
    }
}
