package com.liskovsoft.questvr;

import com.google.android.exoplayer2.SimpleExoPlayer;

/**
 * Hands the app's player over to the VR activity (both live in the same process).
 */
final class VrSession {
    private static SimpleExoPlayer sPlayer;
    private static QuestVr.Callback sCallback;
    private static volatile String sProjectionHint;

    private VrSession() {
    }

    static void set(SimpleExoPlayer player, QuestVr.Callback callback) {
        sPlayer = player;
        sCallback = callback;
    }

    static void setProjectionHint(String projectionType) {
        sProjectionHint = projectionType;
    }

    static String getProjectionHint() {
        return sProjectionHint;
    }

    static SimpleExoPlayer getPlayer() {
        return sPlayer;
    }

    /**
     * Ends the session and notifies the app (once).
     */
    static void finish() {
        QuestVr.Callback callback = sCallback;
        sPlayer = null;
        sCallback = null;

        if (callback != null) {
            callback.onVrFinished();
        }
    }
}
