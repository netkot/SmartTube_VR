package com.liskovsoft.questvr;

import android.content.Context;
import android.content.pm.PackageManager;
import android.os.Build.VERSION;

import com.google.android.exoplayer2.SimpleExoPlayer;

/**
 * Entry point for the app. Safe to call on any device: doesn't touch native code.
 */
public final class QuestVr {
    private static Boolean sIsSupported;

    /**
     * Called on the main thread when the immersive player is closed (by the user or the system).
     * The app should give the video output back to its own (2D) surface.
     */
    public interface Callback {
        void onVrFinished();
    }

    private QuestVr() {
    }

    /**
     * True on VR headsets (Meta Quest) where the immersive player can run.
     */
    /**
     * Pico headsets (Pico OS): standard OpenXR runtime, no Meta/Android VR system features.
     */
    public static boolean isPico() {
        return "pico".equalsIgnoreCase(android.os.Build.MANUFACTURER) || "pico".equalsIgnoreCase(android.os.Build.BRAND);
    }

    public static boolean isSupported(Context context) {
        if (sIsSupported == null) {
            PackageManager pm = context.getPackageManager();
            // Quest doesn't declare android.hardware.vr.headtracking, use Meta's own features.
            // Pico (Pico 4 / Neo 3) declares neither: detect it by the manufacturer.
            sIsSupported = VERSION.SDK_INT >= 29 && (
                    pm.hasSystemFeature("oculus.hardware.standalone_vr") ||
                    pm.hasSystemFeature("horizonos.software.horizon_os") ||
                    pm.hasSystemFeature("android.hardware.vr.headtracking") ||
                    isPico());
        }

        return sIsSupported;
    }

    /**
     * Projection of the current video as reported by YouTube (e.g. EQUIRECTANGULAR, EQUIRECTANGULAR_THREED_TOP_BOTTOM, MESH),
     * null for regular (flat) videos. Used by the Auto mode when the stream itself has no spherical metadata.
     */
    public static void setProjectionHint(String projectionType) {
        VrSession.setProjectionHint(projectionType);
    }

    /**
     * True if YouTube's projection type means a spherical (360/180) video.
     */
    public static boolean isSphericalProjection(String projectionType) {
        return projectionType != null && !projectionType.isEmpty() && !"RECTANGULAR".equals(projectionType);
    }

    /**
     * Switch the given player's video to the immersive mode.
     * The player keeps playing; its video output is redirected to the VR renderer until the user exits.
     * When the user exits, the app's main (2D) activity is brought back.
     */
    public static void start(Context context, SimpleExoPlayer player, Callback callback) {
        if (!isSupported(context) || player == null) {
            return;
        }

        VrSession.set(player, callback);
        VrPlayerActivity.start(context);
    }
}
