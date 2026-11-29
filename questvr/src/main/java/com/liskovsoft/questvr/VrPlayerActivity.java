package com.liskovsoft.questvr;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.graphics.SurfaceTexture;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Surface;

import com.google.android.exoplayer2.C;
import com.google.android.exoplayer2.Format;
import com.google.android.exoplayer2.PlaybackParameters;
import com.google.android.exoplayer2.Player;
import com.google.android.exoplayer2.SimpleExoPlayer;
import com.google.android.exoplayer2.video.VideoFrameMetadataListener;
import com.google.android.exoplayer2.video.VideoListener;
import com.google.android.exoplayer2.video.spherical.Projection;
import com.google.android.exoplayer2.video.spherical.ProjectionDecoder;

import java.util.Arrays;

/**
 * Immersive (OpenXR) player activity for Meta Quest.
 * The rendering happens on a native thread (see questvr.cpp); this class connects it to the app's ExoPlayer.
 */
public class VrPlayerActivity extends Activity {
    private static final String TAG = "QuestVR";
    private static boolean sLibraryLoaded;

    // Input events from the native side (keep in sync with questvr.cpp)
    private static final int INPUT_PLAY_PAUSE = 1;
    private static final int INPUT_SEEK_FORWARD = 2;
    private static final int INPUT_SEEK_BACK = 3;
    private static final int INPUT_NEXT_MODE = 4;

    private static final long SEEK_STEP_MS = 10_000;

    // Projection modes, cycled with the A button
    private static final int MODE_AUTO = 0;
    private static final int MODE_FLAT = 1;
    private static final int MODE_360 = 2;
    private static final int MODE_360_TOP_BOTTOM = 3;
    private static final int MODE_180_LEFT_RIGHT = 4;
    private static final int MODE_FLAT_LEFT_RIGHT = 5;
    private static final int MODE_FLAT_TOP_BOTTOM = 6;
    private static final String[] MODE_NAMES = {"Auto", "Flat", "360", "360 3D TB", "180 3D SBS", "Flat 3D SBS", "Flat 3D TB"};
    private static final String[] MODE_NAMES_RU = {"Авто", "Плоское", "360", "360 3D верх-низ", "180 3D бок о бок",
            "Плоское 3D бок о бок", "Плоское 3D верх-низ"};
    private static final float[] SPEEDS = {0.5f, 0.75f, 1f, 1.25f, 1.5f, 2f};
    private static final long PANEL_REFRESH_MS = 250;
    // Screen aspect ratio override (one eye's picture), 0 = from the video
    private static final float[] ASPECTS = {0, 16f / 9, 4f / 3, 21f / 9, 1f, 9f / 16};
    private static final String[] ASPECT_NAMES = {"Auto", "16:9", "4:3", "21:9", "1:1", "9:16"};
    private static final String PREFS = "questvr";
    private static final String PREF_CURVED = "curved_screen";

    private long mNativeHandle;
    private boolean mReturnStarted;
    private SimpleExoPlayer mPlayer;

    private volatile SurfaceTexture mSurfaceTexture;
    private volatile Surface mVideoSurface;
    private volatile boolean mFrameAvailable;
    private volatile boolean mDestroyed;

    private int mMode = MODE_AUTO;
    private int mAspectIndex; // ASPECTS, per VR session
    private boolean mCurved;  // remembered
    private Format mLastFormat; // from the playback thread
    private float mVideoAspect = 16f / 9f;
    private int mVideoWidth;
    private int mVideoHeight;

    // Control panel (shown by a short trigger click, see questvr.cpp)
    private final VrControlPanel mPanel = new VrControlPanel();
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private boolean mPanelVisible;
    private boolean mPanelPinned;
    private final Runnable mPanelRefresh = this::refreshPanel;

    static void start(Context context) {
        Intent intent = new Intent(context, VrPlayerActivity.class);
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        context.startActivity(intent);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.d(TAG, "onCreate");

        mPlayer = VrSession.getPlayer();
        VrSession.setActivity(this);

        if (mPlayer == null) {
            Log.w(TAG, "No player. Closing VR.");
            finish();
            return;
        }

        if (!sLibraryLoaded) {
            System.loadLibrary("questvr");
            sLibraryLoaded = true;
        }

        mPlayer.addVideoListener(mVideoListener);
        mPlayer.setVideoFrameMetadataListener(mFrameMetadataListener);
        Format format = mPlayer.getVideoFormat();
        if (format != null && format.width > 0 && format.height > 0) {
            mVideoAspect = format.width * format.pixelWidthHeightRatio / format.height;
            mVideoWidth = format.width;
            mVideoHeight = format.height;
        }
        mLastFormat = format;

        mCurved = getSharedPreferences(PREFS, MODE_PRIVATE).getBoolean(PREF_CURVED, false);
        mNativeHandle = nativeCreate(this);
        applyProjection();

        mPlayer.addListener(mPlayerListener);
        updateBuffering(mPlayer.getPlaybackState());
    }

    private void updateBuffering(int playbackState) {
        if (mNativeHandle != 0) {
            nativeSetBuffering(mNativeHandle, playbackState == Player.STATE_BUFFERING);
        }
    }

    private final Player.EventListener mPlayerListener = new Player.EventListener() {
        @Override
        public void onPlayerStateChanged(boolean playWhenReady, int playbackState) {
            updateBuffering(playbackState);
        }
    };

    @Override
    protected void onResume() {
        super.onResume();
        if (mNativeHandle != 0) {
            nativeResume(mNativeHandle);
        }
    }

    @Override
    protected void onPause() {
        if (mNativeHandle != 0) {
            nativePause(mNativeHandle);
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        Log.d(TAG, "onDestroy");
        mDestroyed = true;
        if (VrSession.getActivity() == this) {
            VrSession.setActivity(null);
        }
        mHandler.removeCallbacksAndMessages(null);

        if (mPlayer != null) {
            mPlayer.removeVideoListener(mVideoListener);
            mPlayer.removeListener(mPlayerListener);
            mPlayer.clearVideoFrameMetadataListener(mFrameMetadataListener);
            // Stop writing frames into our surface before the native side releases it
            Surface surface = mVideoSurface;
            if (surface != null) {
                mPlayer.clearVideoSurface(surface);
            }
        }

        if (mNativeHandle != 0) {
            nativeDestroy(mNativeHandle); // waits for the render thread, which releases the video texture
            mNativeHandle = 0;
        }
        mPanel.recycle();

        if (mPlayer != null) {
            mPlayer = null;
            VrSession.finish();
        }

        super.onDestroy();
    }

    // -----------------------------------------------------------------------------------------
    // Projection
    // -----------------------------------------------------------------------------------------

    private void applyProjection() {
        if (mNativeHandle == 0) {
            return;
        }

        Format format = mLastFormat;
        int formatStereo = format != null && format.stereoMode != Format.NO_VALUE ? format.stereoMode : C.STEREO_MODE_MONO;

        switch (mMode) {
            case MODE_FLAT:
                setFlat(C.STEREO_MODE_MONO);
                break;
            case MODE_FLAT_LEFT_RIGHT:
                setFlat(C.STEREO_MODE_LEFT_RIGHT);
                break;
            case MODE_FLAT_TOP_BOTTOM:
                setFlat(C.STEREO_MODE_TOP_BOTTOM);
                break;
            case MODE_360:
                setProjection(Projection.createEquirectangular(C.STEREO_MODE_MONO));
                break;
            case MODE_360_TOP_BOTTOM:
                setProjection(Projection.createEquirectangular(C.STEREO_MODE_TOP_BOTTOM));
                break;
            case MODE_180_LEFT_RIGHT:
                setProjection(Projection.createEquirectangular(50, 36, 36, 180, 180, C.STEREO_MODE_LEFT_RIGHT));
                break;
            case MODE_AUTO:
            default:
                Projection projection = null;
                if (format != null && format.projectionData != null) {
                    projection = ProjectionDecoder.decode(format.projectionData, formatStereo);
                    if (projection == null) {
                        // Spherical metadata we can't parse: assume a plain equirectangular sphere
                        projection = Projection.createEquirectangular(formatStereo);
                    }
                }
                if (projection == null) {
                    // No spherical metadata in the stream: use the projection type reported by YouTube
                    projection = projectionFromHint(VrSession.getProjectionHint());
                }
                String hint = VrSession.getProjectionHint();
                if (projection != null) {
                    setProjection(projection);
                } else if (formatStereo == C.STEREO_MODE_MONO && QuestVr.FLAT_LEFT_RIGHT.equals(hint)) {
                    setFlat(C.STEREO_MODE_LEFT_RIGHT); // flat 3D video, layout from the title
                } else if (formatStereo == C.STEREO_MODE_MONO && QuestVr.FLAT_TOP_BOTTOM.equals(hint)) {
                    setFlat(C.STEREO_MODE_TOP_BOTTOM);
                } else {
                    setFlat(formatStereo);
                }
                break;
        }

        Log.i(TAG, "Projection mode: " + MODE_NAMES[mMode] + ", format: " + describe(format) +
                ", youtube projection: " + VrSession.getProjectionHint());
    }

    private static Projection projectionFromHint(String projectionType) {
        if (!QuestVr.isSphericalProjection(projectionType)) {
            return null;
        }
        if (projectionType.contains("TOP_BOTTOM")) {
            return Projection.createEquirectangular(C.STEREO_MODE_TOP_BOTTOM);
        }
        if (projectionType.contains("LEFT_RIGHT")) {
            return Projection.createEquirectangular(C.STEREO_MODE_LEFT_RIGHT);
        }
        // EQUIRECTANGULAR, or MESH without the mesh data (best guess)
        return Projection.createEquirectangular(C.STEREO_MODE_MONO);
    }

    private void setFlat(int stereoMode) {
        // Aspect of one eye's picture. Half SBS / half OU: both eyes are squeezed into a normal frame, the frame aspect is right.
        // Full SBS (e.g. 3840x1080) / full OU (1920x2160): each eye is a whole frame, halve / double the aspect.
        float aspect = mVideoAspect;
        if (stereoMode == C.STEREO_MODE_LEFT_RIGHT && aspect > 2.6f) {
            aspect /= 2;
        } else if (stereoMode == C.STEREO_MODE_TOP_BOTTOM && aspect < 1.2f) {
            aspect *= 2;
        }
        if (ASPECTS[mAspectIndex] > 0) {
            aspect = ASPECTS[mAspectIndex]; // chosen on the control panel
        }
        nativeSetFlat(mNativeHandle, stereoMode, aspect, mCurved, mVideoWidth, mVideoHeight);
    }

    private void setProjection(Projection projection) {
        Projection.SubMesh left = firstSubMesh(projection.leftMesh);
        Projection.SubMesh right = firstSubMesh(projection.rightMesh);

        if (left == null || right == null) {
            Log.w(TAG, "Unsupported projection mesh. Falling back to the flat screen.");
            setFlat(projection.stereoMode);
            return;
        }

        nativeSetMesh(mNativeHandle, projection.stereoMode,
                left.vertices, left.textureCoords, left.mode,
                right.vertices, right.textureCoords, right.mode);
    }

    private static Projection.SubMesh firstSubMesh(Projection.Mesh mesh) {
        // Same restriction as ExoPlayer's ProjectionRenderer: a single video sub-mesh
        if (mesh == null || mesh.getSubMeshCount() != 1) {
            return null;
        }
        Projection.SubMesh subMesh = mesh.getSubMesh(0);
        return subMesh.textureId == Projection.SubMesh.VIDEO_TEXTURE_ID ? subMesh : null;
    }

    private static String describe(Format format) {
        if (format == null) {
            return "none";
        }
        return format.sampleMimeType + " " + format.width + "x" + format.height +
                ", stereoMode=" + format.stereoMode +
                ", projectionData=" + (format.projectionData != null ? format.projectionData.length + " bytes" : "null");
    }

    private final VideoListener mVideoListener = new VideoListener() {
        @Override
        public void onVideoSizeChanged(int width, int height, int unappliedRotationDegrees, float pixelWidthHeightRatio) {
            if (width > 0 && height > 0) {
                float aspect = width * pixelWidthHeightRatio / height;
                // Size too: the flat screen's layer has the video's own resolution (quality changes)
                if (Math.abs(aspect - mVideoAspect) > 0.001f || width != mVideoWidth || height != mVideoHeight) {
                    mVideoAspect = aspect;
                    mVideoWidth = width;
                    mVideoHeight = height;
                    applyProjection();
                }
            }
        }
    };

    // Called on the playback thread for every rendered frame
    private final VideoFrameMetadataListener mFrameMetadataListener = (presentationTimeUs, releaseTimeNs, format) -> {
        Format last = mLastFormat;
        if (last == format) {
            return;
        }
        boolean projectionChanged = last == null ||
                last.stereoMode != format.stereoMode ||
                !Arrays.equals(last.projectionData, format.projectionData);
        mLastFormat = format;
        if (projectionChanged) {
            runOnUiThread(() -> {
                if (!mDestroyed) {
                    applyProjection();
                }
            });
        }
    };

    // -----------------------------------------------------------------------------------------
    // Called from the native render thread
    // -----------------------------------------------------------------------------------------

    /**
     * The render thread has created an external OES texture (its GL context is current): wrap it into a Surface
     * and redirect the player's video output there.
     */
    @SuppressWarnings("unused")
    private void onVideoTextureCreated(int textureId) {
        SurfaceTexture surfaceTexture = new SurfaceTexture(textureId);
        surfaceTexture.setOnFrameAvailableListener(st -> mFrameAvailable = true);
        Surface surface = new Surface(surfaceTexture);
        mSurfaceTexture = surfaceTexture;
        mVideoSurface = surface;

        runOnUiThread(() -> {
            if (!mDestroyed && mPlayer != null) {
                Log.d(TAG, "Attaching VR video surface");
                mPlayer.setVideoSurface(surface);
            }
        });
    }

    /**
     * Latches the newest video frame into the texture. Returns true if a new frame was latched.
     */
    @SuppressWarnings("unused")
    private boolean updateVideoTexture() {
        SurfaceTexture surfaceTexture = mSurfaceTexture;
        if (surfaceTexture == null || !mFrameAvailable) {
            return false;
        }
        mFrameAvailable = false;
        try {
            surfaceTexture.updateTexImage();
            return true;
        } catch (RuntimeException e) {
            Log.e(TAG, "updateTexImage failed: " + e.getMessage());
            return false;
        }
    }

    /**
     * Render thread is shutting down. The player is already detached from the surface (see onDestroy).
     */
    @SuppressWarnings("unused")
    private void releaseVideoTexture() {
        Surface surface = mVideoSurface;
        SurfaceTexture surfaceTexture = mSurfaceTexture;
        mVideoSurface = null;
        mSurfaceTexture = null;
        if (surface != null) {
            surface.release();
        }
        if (surfaceTexture != null) {
            surfaceTexture.release();
        }
    }

    @SuppressWarnings("unused")
    private void onVrInput(int event) {
        runOnUiThread(() -> {
            if (mDestroyed || mPlayer == null) {
                return;
            }
            switch (event) {
                case INPUT_PLAY_PAUSE:
                    mPlayer.setPlayWhenReady(!mPlayer.getPlayWhenReady());
                    break;
                case INPUT_SEEK_FORWARD:
                    seekBy(SEEK_STEP_MS);
                    break;
                case INPUT_SEEK_BACK:
                    seekBy(-SEEK_STEP_MS);
                    break;
                case INPUT_NEXT_MODE:
                    mMode = (mMode + 1) % MODE_NAMES.length;
                    applyProjection();
                    break;
            }
        });
    }

    // -----------------------------------------------------------------------------------------
    // Control panel
    // -----------------------------------------------------------------------------------------

    /**
     * Render thread: upload the newest panel picture into the GL texture. True if uploaded.
     */
    @SuppressWarnings("unused")
    private boolean updatePanelTexture(int texture) {
        return mPanel.upload(texture);
    }

    /**
     * Render thread: panel element under the ray (u, v from the top left corner), -1 = none.
     */
    @SuppressWarnings("unused")
    private int panelHitTest(float u, float v) {
        return mPanel.hitTest(u, v);
    }

    @SuppressWarnings("unused")
    private void onPanelHover(int id) {
        runOnUiThread(() -> {
            if (!mDestroyed && mPanel.hover != id) {
                mPanel.hover = id;
                mPanel.draw();
            }
        });
    }

    @SuppressWarnings("unused")
    private void onPanelVisible(boolean visible) {
        runOnUiThread(() -> {
            if (mDestroyed) {
                return;
            }
            mPanelVisible = visible;
            mHandler.removeCallbacks(mPanelRefresh);
            if (visible) {
                refreshPanel();
            } else {
                mPanel.menuOpen = false;
                mPanel.menuPage = VrControlPanel.PAGE_MAIN;
                mPanel.hover = VrControlPanel.NONE;
                updatePinned();
            }
        });
    }

    @SuppressWarnings("unused")
    private void onPanelClick(int id, float u, float v) {
        runOnUiThread(() -> {
            if (mDestroyed || mPlayer == null) {
                return;
            }
            switch (id) {
                case VrControlPanel.EXIT:
                    returnToPanel();
                    finish();
                    return;
                case VrControlPanel.BACK:
                    seekBy(-SEEK_STEP_MS);
                    break;
                case VrControlPanel.PLAY:
                    mPlayer.setPlayWhenReady(!mPlayer.getPlayWhenReady());
                    break;
                case VrControlPanel.FORWARD:
                    seekBy(SEEK_STEP_MS);
                    break;
                case VrControlPanel.SETTINGS:
                    mPanel.menuOpen = !mPanel.menuOpen;
                    mPanel.menuPage = VrControlPanel.PAGE_MAIN;
                    break;
                case VrControlPanel.MENU_QUALITY:
                    QuestVr.QualityControl quality = VrSession.getQualityControl();
                    if (quality != null) {
                        java.util.List<String> list = quality.getQualities();
                        mPanel.qualities = list != null ? list.toArray(new String[0]) : new String[0];
                        mPanel.selectedQuality = quality.getSelectedQuality();
                        mPanel.menuPage = VrControlPanel.PAGE_QUALITY;
                    }
                    break;
                case VrControlPanel.QUALITY_BACK:
                    mPanel.menuPage = VrControlPanel.PAGE_MAIN;
                    break;
                case VrControlPanel.PROGRESS:
                    long duration = mPlayer.getDuration();
                    if (duration != C.TIME_UNSET && duration > 0) {
                        mPlayer.seekTo(Math.min(duration - 1000, (long) (duration * VrControlPanel.progressFraction(u))));
                    }
                    break;
                case VrControlPanel.MENU_MODE:
                    mMode = (mMode + 1) % MODE_NAMES.length;
                    applyProjection();
                    break;
                case VrControlPanel.MENU_SPEED:
                    float speed = mPlayer.getPlaybackParameters().speed;
                    int next = 0;
                    for (int i = 0; i < SPEEDS.length; i++) {
                        if (Math.abs(SPEEDS[i] - speed) < 0.01f) {
                            next = (i + 1) % SPEEDS.length;
                            break;
                        }
                    }
                    mPlayer.setPlaybackParameters(new PlaybackParameters(SPEEDS[next]));
                    break;
                case VrControlPanel.MENU_SCREEN:
                    mCurved = !mCurved;
                    getSharedPreferences(PREFS, MODE_PRIVATE).edit().putBoolean(PREF_CURVED, mCurved).apply();
                    applyProjection();
                    break;
                case VrControlPanel.MENU_ASPECT:
                    mAspectIndex = (mAspectIndex + 1) % ASPECTS.length;
                    applyProjection();
                    break;
                case VrControlPanel.MENU_RECENTER:
                    if (mNativeHandle != 0) {
                        nativeRecenter(mNativeHandle);
                    }
                    break;
                default:
                    if (id >= VrControlPanel.QUALITY_ITEM) {
                        QuestVr.QualityControl control = VrSession.getQualityControl();
                        int index = id - VrControlPanel.QUALITY_ITEM;
                        if (control != null) {
                            Log.i(TAG, "Quality: " + (index < mPanel.qualities.length ? mPanel.qualities[index] : index));
                            control.selectQuality(index);
                        }
                        mPanel.selectedQuality = index;
                        mPanel.menuPage = VrControlPanel.PAGE_MAIN;
                    }
                    break;
            }
            refreshPanel();
        });
    }

    /**
     * Main thread: panel state from the player, redrawn while the panel is shown.
     */
    private void refreshPanel() {
        mHandler.removeCallbacks(mPanelRefresh);
        if (mDestroyed || mPlayer == null || !mPanelVisible) {
            return;
        }
        VrControlPanel panel = mPanel;
        long duration = mPlayer.getDuration();
        panel.title = VrSession.getTitle();
        panel.durationMs = duration != C.TIME_UNSET ? duration : 0;
        panel.positionMs = mPlayer.getCurrentPosition();
        panel.bufferedMs = mPlayer.getBufferedPosition();
        panel.playing = mPlayer.getPlayWhenReady();
        panel.modeValue = (panel.isRussian() ? MODE_NAMES_RU : MODE_NAMES)[mMode];
        Format videoFormat = mPlayer.getVideoFormat();
        panel.qualityValue = videoFormat != null && videoFormat.height > 0 ?
                Math.min(videoFormat.width, videoFormat.height) + "p" + (videoFormat.frameRate > 40 ? Math.round(videoFormat.frameRate) : "") : "";
        boolean ru = panel.isRussian();
        panel.screenValue = mCurved ? (ru ? "Скруглённый" : "Curved") : (ru ? "Плоский" : "Flat");
        panel.aspectValue = mAspectIndex == 0 ? (ru ? "Авто" : "Auto") : ASPECT_NAMES[mAspectIndex];
        float speed = mPlayer.getPlaybackParameters().speed;
        panel.speedValue = Math.abs(speed - 1f) < 0.01f ? (panel.isRussian() ? "Обычная" : "Normal") :
                (speed == (int) speed ? String.valueOf((int) speed) : String.valueOf(speed)) + "x";
        panel.draw();
        updatePinned();
        mHandler.postDelayed(mPanelRefresh, PANEL_REFRESH_MS);
    }

    private void updatePinned() {
        boolean pinned = mPanelVisible && (mPanel.menuOpen || (mPlayer != null && !mPlayer.getPlayWhenReady()));
        if (pinned != mPanelPinned && mNativeHandle != 0) {
            mPanelPinned = pinned;
            nativeSetPanelPinned(mNativeHandle, pinned);
        }
    }

    private void seekBy(long deltaMs) {
        long position = Math.max(0, mPlayer.getCurrentPosition() + deltaMs);
        long duration = mPlayer.getDuration();
        if (duration != C.TIME_UNSET && duration > 0) {
            position = Math.min(position, duration - 1000);
        }
        mPlayer.seekTo(position);
    }

    /**
     * Called from the native render thread when the OpenXR session is over (user pressed exit or the runtime stopped us).
     */
    @SuppressWarnings("unused")
    private void onNativeExit() {
        Log.d(TAG, "onNativeExit");
        runOnUiThread(() -> {
            returnToPanel();
            if (!isFinishing()) {
                finish();
            }
        });
    }

    /**
     * Close VR from the app's side (main thread).
     */
    void close() {
        if (mDestroyed || isFinishing()) {
            return;
        }
        Log.i(TAG, "Closing VR: the app closed its player");
        returnToPanel();
        finish();
    }

    /**
     * Quest doesn't restore the 2D window after an immersive app exits: bring the app's main activity back explicitly.
     */
    private void returnToPanel() {
        if (mReturnStarted) {
            return;
        }
        mReturnStarted = true;

        Intent intent = getPackageManager().getLaunchIntentForPackage(getPackageName());
        if (intent == null) {
            Log.w(TAG, "No launch intent for " + getPackageName());
            return;
        }
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            startActivity(intent);
        } catch (Exception e) {
            Log.e(TAG, "Can't return to the panel: " + e.getMessage());
        }
    }

    private static native long nativeCreate(Activity activity);
    private static native void nativeResume(long handle);
    private static native void nativePause(long handle);
    private static native void nativeDestroy(long handle);
    private static native void nativeSetBuffering(long handle, boolean buffering);
    private static native void nativeSetMesh(long handle, int stereoMode,
                                             float[] leftVertices, float[] leftTexCoords, int leftDrawMode,
                                             float[] rightVertices, float[] rightTexCoords, int rightDrawMode);
    private static native void nativeSetFlat(long handle, int stereoMode, float aspect, boolean curved,
                                             int videoWidth, int videoHeight);
    private static native void nativeRecenter(long handle);
    private static native void nativeSetPanelPinned(long handle, boolean pinned);
}
