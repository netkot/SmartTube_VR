package com.liskovsoft.questvr;

import com.google.android.exoplayer2.SimpleExoPlayer;

/**
 * Hands the app's player over to the VR activity (both live in the same process).
 */
final class VrSession {
    private static SimpleExoPlayer sPlayer;
    private static QuestVr.Callback sCallback;
    private static volatile String sProjectionHint;
    private static volatile String sTitle;
    private static QuestVr.QualityControl sQualityControl;
    private static java.lang.ref.WeakReference<VrPlayerActivity> sActivity;

    private VrSession() {
    }

    static void set(SimpleExoPlayer player, QuestVr.Callback callback) {
        sPlayer = player;
        sCallback = callback;
    }

    static void setProjectionHint(String projectionType) {
        sProjectionHint = projectionType;
    }

    static void setActivity(VrPlayerActivity activity) {
        sActivity = activity != null ? new java.lang.ref.WeakReference<>(activity) : null;
    }

    static VrPlayerActivity getActivity() {
        return sActivity != null ? sActivity.get() : null;
    }

    static void setQualityControl(QuestVr.QualityControl control) {
        sQualityControl = control;
    }

    static QuestVr.QualityControl getQualityControl() {
        return sQualityControl;
    }

    static void setTitle(String title) {
        sTitle = title;
    }

    static String getTitle() {
        return sTitle;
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
