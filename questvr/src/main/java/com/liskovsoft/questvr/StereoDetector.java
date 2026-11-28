package com.liskovsoft.questvr;

import android.graphics.Bitmap;
import android.graphics.SurfaceTexture;
import android.os.Build.VERSION;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.PixelCopy;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;

/**
 * Finds flat stereo pairs (SBS / OU) by the picture itself: most 3D videos on YouTube have no stereo metadata
 * and nothing in the title. In a stereo pair both halves of the frame show the same scene (shifted by a few pixels
 * of parallax), in a regular video they don't.
 */
public final class StereoDetector {
    private static final String TAG = "QuestVR";

    public static final int UNKNOWN = 0; // frame too dark / flat to tell
    public static final int MONO = 1;
    public static final int LEFT_RIGHT = 2;
    public static final int TOP_BOTTOM = 3;

    // Small copy of the frame: enough to compare halves, cheap to analyze
    private static final int WIDTH = 128;
    private static final int HEIGHT = 72;
    // Halves are "the same picture" when the difference is this small compared to the picture's own contrast
    private static final float MATCH_RATIO = 0.35f;
    // ...and clearly better than the other layout (a uniform picture would match both)
    private static final float OTHER_RATIO = 0.6f;
    private static final float MIN_CONTRAST = 6f; // 0..255

    public interface Callback {
        void onResult(int layout);
    }

    private StereoDetector() {
    }

    /**
     * Copy the current frame of the 2D player (SurfaceView or TextureView) and analyze it. The callback runs on the main thread.
     */
    public static void detect(View videoView, Callback callback) {
        try {
            if (videoView instanceof TextureView) {
                Bitmap bitmap = ((TextureView) videoView).getBitmap(WIDTH, HEIGHT);
                callback.onResult(bitmap != null ? analyze(bitmap) : UNKNOWN);
                return;
            }
            if (videoView instanceof SurfaceView && VERSION.SDK_INT >= 24) {
                SurfaceView surfaceView = (SurfaceView) videoView;
                if (surfaceView.getHolder().getSurface() == null || !surfaceView.getHolder().getSurface().isValid()) {
                    callback.onResult(UNKNOWN);
                    return;
                }
                Bitmap bitmap = Bitmap.createBitmap(WIDTH, HEIGHT, Bitmap.Config.ARGB_8888);
                PixelCopy.request(surfaceView, bitmap, result ->
                        callback.onResult(result == PixelCopy.SUCCESS ? analyze(bitmap) : UNKNOWN),
                        new Handler(Looper.getMainLooper()));
                return;
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Stereo detection: can't copy the frame: " + e.getMessage());
        }
        callback.onResult(UNKNOWN);
    }

    static int analyze(Bitmap bitmap) {
        int w = bitmap.getWidth();
        int h = bitmap.getHeight();
        int[] pixels = new int[w * h];
        bitmap.getPixels(pixels, 0, w, 0, 0, w, h);
        float[] luma = new float[w * h];
        double sum = 0;
        for (int i = 0; i < pixels.length; i++) {
            int p = pixels[i];
            luma[i] = 0.299f * ((p >> 16) & 0xff) + 0.587f * ((p >> 8) & 0xff) + 0.114f * (p & 0xff);
            sum += luma[i];
        }
        float mean = (float) (sum / luma.length);
        double dev = 0;
        for (float v : luma) {
            dev += Math.abs(v - mean);
        }
        float contrast = (float) (dev / luma.length);
        if (contrast < MIN_CONTRAST) {
            return UNKNOWN;
        }

        // Left vs right half (parallax: allow a horizontal shift), top vs bottom half (same)
        float lr = bestDiff(luma, w, h, 0, 0, w / 2, 0, w / 2, h) / contrast;
        float tb = bestDiff(luma, w, h, 0, 0, 0, h / 2, w, h / 2) / contrast;

        int result = MONO;
        if (lr < MATCH_RATIO && lr < tb * OTHER_RATIO) {
            result = LEFT_RIGHT;
        } else if (tb < MATCH_RATIO && tb < lr * OTHER_RATIO) {
            result = TOP_BOTTOM;
        }
        Log.d(TAG, String.format("Stereo detection: lr=%.2f tb=%.2f contrast=%.1f -> %d", lr, tb, contrast, result));
        return result;
    }

    /**
     * Mean absolute difference between two regions of the same size, minimal over small horizontal shifts.
     */
    private static float bestDiff(float[] luma, int w, int h, int ax, int ay, int bx, int by, int rw, int rh) {
        int maxShift = Math.max(1, rw / 16);
        float best = Float.MAX_VALUE;
        for (int shift = -maxShift; shift <= maxShift; shift++) {
            double diff = 0;
            int count = 0;
            for (int y = 0; y < rh; y++) {
                for (int x = maxShift; x < rw - maxShift; x++) {
                    float a = luma[(ay + y) * w + ax + x];
                    float b = luma[(by + y) * w + bx + x + shift];
                    diff += Math.abs(a - b);
                    count++;
                }
            }
            best = Math.min(best, (float) (diff / Math.max(1, count)));
        }
        return best;
    }
}
