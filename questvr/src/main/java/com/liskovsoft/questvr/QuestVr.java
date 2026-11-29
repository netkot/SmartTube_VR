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

    /**
     * Video quality for the VR control panel (the app's own format selection). Called on the main thread.
     */
    public interface QualityControl {
        /**
         * Names of the available qualities, best first.
         */
        java.util.List<String> getQualities();

        /**
         * Index of the selected one in the last {@link #getQualities()}, -1 if none.
         */
        int getSelectedQuality();

        void selectQuality(int index);
    }

    private QuestVr() {
    }

    /**
     * Closes the immersive player (if open) and brings the app's window back. E.g. the app closes its player
     * when the video ends: there's nothing left to show in VR.
     */
    public static void stop() {
        VrPlayerActivity activity = VrSession.getActivity();
        if (activity != null) {
            activity.close();
        }
    }

    public static void setQualityControl(QualityControl control) {
        VrSession.setQualityControl(control);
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
     * Title of the current video, shown on the VR control panel.
     */
    public static void setVideoTitle(String title) {
        VrSession.setTitle(title);
    }

    /**
     * True if YouTube's projection type means a spherical (360/180) video.
     */
    public static boolean isSphericalProjection(String projectionType) {
        return projectionType != null && !projectionType.isEmpty() && !"RECTANGULAR".equals(projectionType)
                && !isFlatStereoProjection(projectionType);
    }

    /**
     * Flat (rectangular) stereo video: shown on the virtual screen in 3D, see {@link #flatStereoFromTitle(String)}.
     */
    public static final String FLAT_LEFT_RIGHT = "FLAT_LEFT_RIGHT";
    public static final String FLAT_TOP_BOTTOM = "FLAT_TOP_BOTTOM";

    public static boolean isFlatStereoProjection(String projectionType) {
        return FLAT_LEFT_RIGHT.equals(projectionType) || FLAT_TOP_BOTTOM.equals(projectionType);
    }

    /**
     * True for any video the VR player should open by itself: spherical (360/180) or flat stereo.
     */
    public static boolean isVrProjection(String projectionType) {
        return isSphericalProjection(projectionType) || isFlatStereoProjection(projectionType);
    }

    // Flat 3D videos have no stereo metadata on YouTube (plain RECTANGULAR formats), only the title says it,
    // e.g. "... in 3D SBS", "3D Half OU". A layout word alone isn't enough ("side by side comparison", SBS TV channel).
    private static final java.util.regex.Pattern TITLE_3D =
            java.util.regex.Pattern.compile("(?iu)(\\b3d\\b|\\b3д\\b|стерео|\\bstereo(scopic)?\\b)");
    private static final java.util.regex.Pattern TITLE_LEFT_RIGHT =
            java.util.regex.Pattern.compile("(?iu)\\b(h?sbs|half[ -]?sbs|full[ -]?sbs|side[ -]?by[ -]?side|lr)\\b");
    private static final java.util.regex.Pattern TITLE_TOP_BOTTOM =
            java.util.regex.Pattern.compile("(?iu)\\b(h?ou|half[ -]?ou|full[ -]?ou|over[ -]?under|top[ -]?(and[ -]?|&[ -]?)?bottom|h?tab|tb)\\b");

    /**
     * Stereo layout of a flat 3D video from its title ({@link #FLAT_LEFT_RIGHT}, {@link #FLAT_TOP_BOTTOM}), null if not 3D.
     */
    public static String flatStereoFromTitle(String title) {
        if (title == null || !TITLE_3D.matcher(title).find()) {
            return null;
        }
        if (TITLE_LEFT_RIGHT.matcher(title).find()) {
            return FLAT_LEFT_RIGHT;
        }
        if (TITLE_TOP_BOTTOM.matcher(title).find()) {
            return FLAT_TOP_BOTTOM;
        }
        return null;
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
