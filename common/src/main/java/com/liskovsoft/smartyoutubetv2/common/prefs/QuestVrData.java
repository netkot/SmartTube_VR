package com.liskovsoft.smartyoutubetv2.common.prefs;

import android.annotation.SuppressLint;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.os.Build.VERSION;

/**
 * Quest VR settings.
 */
public class QuestVrData {
    private static final String PREFS_NAME = "quest_vr_data";
    private static final String SPHERICAL_QUALITY = "spherical_quality";
    /**
     * Spherical (180/360) videos: the best quality the decoder can play.
     */
    public static final int QUALITY_MAX = 0;
    /**
     * Spherical (180/360) videos: same quality as regular videos (the player's usual preset).
     */
    public static final int QUALITY_DEFAULT = -1;
    @SuppressLint("StaticFieldLeak")
    private static QuestVrData sInstance;
    private final Context mContext;
    private final SharedPreferences mPrefs;
    private Boolean mIsQuest;

    private QuestVrData(Context context) {
        mContext = context.getApplicationContext();
        mPrefs = mContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }

    public static QuestVrData instance(Context context) {
        if (sInstance == null) {
            sInstance = new QuestVrData(context);
        }

        return sInstance;
    }

    /**
     * True on VR headsets: Meta Quest, Pico (same check as the VR module).
     */
    public boolean isQuestDevice() {
        if (mIsQuest == null) {
            PackageManager pm = mContext.getPackageManager();
            mIsQuest = VERSION.SDK_INT >= 29 && (
                    pm.hasSystemFeature("oculus.hardware.standalone_vr") ||
                    pm.hasSystemFeature("horizonos.software.horizon_os") ||
                    pm.hasSystemFeature("android.hardware.vr.headtracking") ||
                    "pico".equalsIgnoreCase(android.os.Build.MANUFACTURER) ||
                    "pico".equalsIgnoreCase(android.os.Build.BRAND));
        }

        return mIsQuest;
    }

    /**
     * Max height for spherical videos ({@link #QUALITY_MAX}, {@link #QUALITY_DEFAULT} or e.g. 2160).
     */
    public int getSphericalQuality() {
        return mPrefs.getInt(SPHERICAL_QUALITY, QUALITY_MAX);
    }

    public void setSphericalQuality(int quality) {
        mPrefs.edit().putInt(SPHERICAL_QUALITY, quality).apply();
    }
}
