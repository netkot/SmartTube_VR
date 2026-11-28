package com.liskovsoft.questvr;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PorterDuff;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.opengl.GLES20;
import android.opengl.GLUtils;
import android.text.TextUtils;

/**
 * Control panel of the VR player, styled after the official YouTube VR app: floating round buttons,
 * the title above them, red progress bar below, settings card above on the right.
 * Drawn on the main thread into a bitmap, uploaded into a GL texture on the render thread (see questvr.cpp,
 * the panel quad is 1.6 x 0.8 m: keep the aspect of WIDTH x HEIGHT).
 */
final class VrControlPanel {
    static final int WIDTH = 1600;
    static final int HEIGHT = 800;

    // Elements (hit test ids)
    static final int NONE = -1;
    static final int EXIT = 0;
    static final int BACK = 1;
    static final int PLAY = 2;
    static final int FORWARD = 3;
    static final int SETTINGS = 4;
    static final int PROGRESS = 5;
    static final int MENU_MODE = 6;
    static final int MENU_SPEED = 7;
    static final int MENU_RECENTER = 8;
    static final int MENU_CARD = 9; // card background: on the panel, no action
    static final int MENU_QUALITY = 10;
    static final int QUALITY_BACK = 11;
    static final int QUALITY_ITEM = 100; // + index in qualities
    static final int MENU_SCREEN = 12;
    static final int MENU_ASPECT = 13;

    static final int PAGE_MAIN = 0;
    static final int PAGE_QUALITY = 1;
    private static final int[] MENU_IDS = {MENU_MODE, MENU_QUALITY, MENU_SPEED, MENU_SCREEN, MENU_ASPECT, MENU_RECENTER};

    // Layout (px)
    private static final float ROW_Y = 630;
    private static final float[] BUTTON_X = {330, 565, 800, 1035, 1270};
    private static final float[] BUTTON_R = {46, 50, 66, 50, 50};
    private static final float TITLE_Y = 540;
    private static final float BAR_Y = 740;
    private static final float BAR_LEFT = 380;
    private static final float BAR_RIGHT = 1220;
    private static final RectF CARD = new RectF(880, 10, 1560, 485);
    private static final float CARD_ROW_TOP = 25;
    private static final float CARD_ROW_HEIGHT = 75;
    private static final int MENU_ROWS = 6;
    // Quality page: header, then the list in up to two columns
    private static final float LIST_HEADER_TOP = 25;
    private static final float LIST_HEADER_HEIGHT = 70;
    private static final float LIST_TOP = 100;
    private static final float LIST_ROW_HEIGHT = 60;
    private static final int LIST_ROWS = 6;

    // State (main thread)
    String title;
    long positionMs;
    long durationMs;
    long bufferedMs;
    boolean playing;
    int hover = NONE;
    String modeValue = "";
    String speedValue = "";
    String qualityValue = "";
    String screenValue = "";
    String aspectValue = "";
    volatile boolean menuOpen;
    volatile int menuPage = PAGE_MAIN;
    volatile String[] qualities = new String[0];
    int selectedQuality = -1;

    private final boolean mRussian = "ru".equals(java.util.Locale.getDefault().getLanguage());
    private final Paint mPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint mText = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path mPath = new Path();

    // Double buffer: the main thread draws into mDrawBitmap, the render thread uploads mReadyBitmap
    private Bitmap mDrawBitmap = Bitmap.createBitmap(WIDTH, HEIGHT, Bitmap.Config.ARGB_8888);
    private Bitmap mReadyBitmap = Bitmap.createBitmap(WIDTH, HEIGHT, Bitmap.Config.ARGB_8888);
    private boolean mDirty;
    private final Object mLock = new Object();

    VrControlPanel() {
        mText.setColor(Color.WHITE);
        mText.setTypeface(Typeface.create(Typeface.SANS_SERIF, Typeface.NORMAL));
    }

    // -----------------------------------------------------------------------------------------
    // Hit test (render thread): u, v in 0..1 from the top left corner
    // -----------------------------------------------------------------------------------------

    int hitTest(float u, float v) {
        float x = u * WIDTH;
        float y = v * HEIGHT;
        if (menuOpen && CARD.contains(x, y)) {
            if (menuPage == PAGE_QUALITY) {
                if (y >= LIST_HEADER_TOP && y < LIST_HEADER_TOP + LIST_HEADER_HEIGHT) {
                    return QUALITY_BACK;
                }
                int index = qualityIndexAt(x, y);
                return index >= 0 ? QUALITY_ITEM + index : MENU_CARD;
            }
            int row = (int) ((y - CARD_ROW_TOP) / CARD_ROW_HEIGHT);
            if (y >= CARD_ROW_TOP && row >= 0 && row < MENU_ROWS) {
                return MENU_IDS[row];
            }
            return MENU_CARD;
        }
        for (int i = 0; i < BUTTON_X.length; i++) {
            float dx = x - BUTTON_X[i];
            float dy = y - ROW_Y;
            float r = BUTTON_R[i] + 12;
            if (dx * dx + dy * dy <= r * r) {
                return EXIT + i;
            }
        }
        if (x >= BAR_LEFT - 15 && x <= BAR_RIGHT + 15 && Math.abs(y - BAR_Y) <= 35) {
            return PROGRESS;
        }
        return NONE;
    }

    private int qualityIndexAt(float x, float y) {
        String[] list = qualities;
        if (y < LIST_TOP) {
            return -1;
        }
        int row = (int) ((y - LIST_TOP) / LIST_ROW_HEIGHT);
        int column = list.length > LIST_ROWS && x >= CARD.centerX() ? 1 : 0;
        if (row >= LIST_ROWS) {
            return -1;
        }
        int index = column * LIST_ROWS + row;
        return index < list.length ? index : -1;
    }

    private RectF qualityRowRect(int index, int count) {
        int column = index / LIST_ROWS;
        int row = index % LIST_ROWS;
        float left = CARD.left + 16;
        float right = CARD.right - 16;
        if (count > LIST_ROWS) {
            float mid = CARD.centerX();
            left = column == 0 ? CARD.left + 16 : mid + 4;
            right = column == 0 ? mid - 4 : CARD.right - 16;
        }
        float top = LIST_TOP + row * LIST_ROW_HEIGHT;
        return new RectF(left, top + 4, right, top + LIST_ROW_HEIGHT - 4);
    }

    /**
     * Progress bar position (0..1) of the panel's u coordinate.
     */
    static float progressFraction(float u) {
        float x = u * WIDTH;
        return Math.max(0, Math.min(1, (x - BAR_LEFT) / (BAR_RIGHT - BAR_LEFT)));
    }

    // -----------------------------------------------------------------------------------------
    // Texture (render thread, GL context current)
    // -----------------------------------------------------------------------------------------

    boolean upload(int texture) {
        synchronized (mLock) {
            if (!mDirty) {
                return false;
            }
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, texture);
            GLUtils.texImage2D(GLES20.GL_TEXTURE_2D, 0, mReadyBitmap, 0);
            GLES20.glGenerateMipmap(GLES20.GL_TEXTURE_2D);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, 0);
            mDirty = false;
            return true;
        }
    }

    void recycle() {
        synchronized (mLock) {
            mDrawBitmap.recycle();
            mReadyBitmap.recycle();
        }
    }

    // -----------------------------------------------------------------------------------------
    // Drawing (main thread)
    // -----------------------------------------------------------------------------------------

    void draw() {
        Bitmap bitmap = mDrawBitmap;
        if (bitmap.isRecycled()) {
            return;
        }
        Canvas canvas = new Canvas(bitmap);
        canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR);

        drawTitle(canvas);
        drawButtons(canvas);
        drawProgress(canvas);
        if (menuOpen) {
            if (menuPage == PAGE_QUALITY) {
                drawQualityPage(canvas);
            } else {
                drawMenu(canvas);
            }
        }

        synchronized (mLock) {
            mDrawBitmap = mReadyBitmap;
            mReadyBitmap = bitmap;
            mDirty = true;
        }
    }

    private void shadow(Paint paint) {
        paint.setShadowLayer(6, 0, 2, 0xAA000000);
    }

    private void drawTitle(Canvas canvas) {
        if (TextUtils.isEmpty(title)) {
            return;
        }
        mText.setTextSize(34);
        mText.setTextAlign(Paint.Align.CENTER);
        mText.setFakeBoldText(false);
        shadow(mText);
        CharSequence text = TextUtils.ellipsize(title, new android.text.TextPaint(mText), 1150, TextUtils.TruncateAt.END);
        canvas.drawText(text, 0, text.length(), WIDTH / 2f, TITLE_Y, mText);
        mText.clearShadowLayer();
    }

    private void drawButtons(Canvas canvas) {
        for (int i = 0; i < BUTTON_X.length; i++) {
            int id = EXIT + i;
            float cx = BUTTON_X[i];
            float r = BUTTON_R[i];
            int alpha = id == PLAY ? (hover == id ? 0x80 : 0x55) : (hover == id || (id == SETTINGS && menuOpen) ? 0x50 : 0);
            if (alpha > 0) {
                mPaint.setStyle(Paint.Style.FILL);
                mPaint.setColor(Color.argb(alpha, 0xC8, 0xC8, 0xC8));
                canvas.drawCircle(cx, ROW_Y, r, mPaint);
            }
            mPaint.setColor(Color.WHITE);
            shadow(mPaint);
            switch (id) {
                case EXIT: drawExitIcon(canvas, cx, ROW_Y); break;
                case BACK: drawSeekIcon(canvas, cx, ROW_Y, false); break;
                case PLAY: drawPlayIcon(canvas, cx, ROW_Y); break;
                case FORWARD: drawSeekIcon(canvas, cx, ROW_Y, true); break;
                case SETTINGS: drawGearIcon(canvas, cx, ROW_Y); break;
            }
            mPaint.clearShadowLayer();
        }
    }

    private void drawPlayIcon(Canvas canvas, float cx, float cy) {
        mPaint.setStyle(Paint.Style.FILL);
        if (playing) {
            canvas.drawRoundRect(new RectF(cx - 17, cy - 22, cx - 5, cy + 22), 3, 3, mPaint);
            canvas.drawRoundRect(new RectF(cx + 5, cy - 22, cx + 17, cy + 22), 3, 3, mPaint);
        } else {
            mPath.reset();
            mPath.moveTo(cx - 13, cy - 24);
            mPath.lineTo(cx + 23, cy);
            mPath.lineTo(cx - 13, cy + 24);
            mPath.close();
            canvas.drawPath(mPath, mPaint);
        }
    }

    // Circular arrow with "10" inside (YouTube's replay/forward 10)
    private void drawSeekIcon(Canvas canvas, float cx, float cy, boolean forward) {
        float r = 24;
        mPaint.setStyle(Paint.Style.STROKE);
        mPaint.setStrokeWidth(4.5f);
        mPaint.setStrokeCap(Paint.Cap.ROUND);
        RectF oval = new RectF(cx - r, cy - r, cx + r, cy + r);
        // Open at the top: forward starts at the top going clockwise, back mirrors it
        canvas.drawArc(oval, forward ? -60 : -120, forward ? 300 : -300, false, mPaint);
        // Arrow head at the top
        float ax = cx + (forward ? r * 0.5f : -r * 0.5f);
        float ay = cy - r * 0.866f;
        mPaint.setStyle(Paint.Style.FILL);
        mPath.reset();
        float dir = forward ? 1 : -1;
        mPath.moveTo(ax + dir * 9, ay);
        mPath.lineTo(ax - dir * 4, ay - 9);
        mPath.lineTo(ax - dir * 4, ay + 9);
        mPath.close();
        canvas.drawPath(mPath, mPaint);
        mText.setTextSize(19);
        mText.setTextAlign(Paint.Align.CENTER);
        mText.setFakeBoldText(true);
        canvas.drawText("10", cx, cy + 7, mText);
        mText.setFakeBoldText(false);
    }

    // Gear: ring with 8 teeth
    private void drawGearIcon(Canvas canvas, float cx, float cy) {
        mPaint.setStyle(Paint.Style.FILL);
        for (int i = 0; i < 8; i++) {
            canvas.save();
            canvas.rotate(i * 45, cx, cy);
            canvas.drawRoundRect(new RectF(cx - 5.5f, cy - 27, cx + 5.5f, cy - 15), 2, 2, mPaint);
            canvas.restore();
        }
        mPaint.setStyle(Paint.Style.STROKE);
        mPaint.setStrokeWidth(10);
        canvas.drawCircle(cx, cy, 13, mPaint);
    }

    // "Exit VR": two arrows pointing to the center
    private void drawExitIcon(Canvas canvas, float cx, float cy) {
        mPaint.setStyle(Paint.Style.STROKE);
        mPaint.setStrokeWidth(4.5f);
        mPaint.setStrokeCap(Paint.Cap.ROUND);
        mPaint.setStrokeJoin(Paint.Join.ROUND);
        for (int s = -1; s <= 1; s += 2) {
            // diagonal from the outer corner to near the center, with an L-shaped head at the inner end
            float ox = cx - s * 20, oy = cy + s * 20;
            float ix = cx - s * 4, iy = cy + s * 4;
            canvas.drawLine(ox, oy, ix, iy, mPaint);
            mPath.reset();
            mPath.moveTo(ix - s * 12, iy);
            mPath.lineTo(ix, iy);
            mPath.lineTo(ix, iy + s * 12);
            canvas.drawPath(mPath, mPaint);
        }
    }

    private void drawProgress(Canvas canvas) {
        mText.setTextSize(30);
        shadow(mText);
        mText.setTextAlign(Paint.Align.RIGHT);
        canvas.drawText(formatTime(positionMs), BAR_LEFT - 30, BAR_Y + 11, mText);
        mText.setTextAlign(Paint.Align.LEFT);
        canvas.drawText(formatTime(durationMs), BAR_RIGHT + 30, BAR_Y + 11, mText);
        mText.clearShadowLayer();

        float width = BAR_RIGHT - BAR_LEFT;
        float played = durationMs > 0 ? Math.min(1, positionMs / (float) durationMs) : 0;
        float buffered = durationMs > 0 ? Math.min(1, bufferedMs / (float) durationMs) : 0;
        boolean hovered = hover == PROGRESS;
        float h = hovered ? 7 : 4;
        mPaint.setStyle(Paint.Style.FILL);
        mPaint.setColor(0x66FFFFFF);
        canvas.drawRoundRect(new RectF(BAR_LEFT, BAR_Y - h / 2, BAR_RIGHT, BAR_Y + h / 2), h / 2, h / 2, mPaint);
        mPaint.setColor(0x99FFFFFF);
        canvas.drawRoundRect(new RectF(BAR_LEFT, BAR_Y - h / 2, BAR_LEFT + width * buffered, BAR_Y + h / 2), h / 2, h / 2, mPaint);
        mPaint.setColor(0xFFFF0000);
        float px = BAR_LEFT + width * played;
        canvas.drawRoundRect(new RectF(BAR_LEFT, BAR_Y - h / 2, px, BAR_Y + h / 2), h / 2, h / 2, mPaint);
        canvas.drawCircle(px, BAR_Y, hovered ? 16 : 12, mPaint);
    }

    private void drawMenu(Canvas canvas) {
        mPaint.setStyle(Paint.Style.FILL);
        mPaint.setColor(0xF2212121);
        canvas.drawRoundRect(CARD, 28, 28, mPaint);

        String[] labels = mRussian ?
                new String[] {"Проекция", "Качество", "Скорость", "Экран", "Пропорции", "Вернуть экран"} :
                new String[] {"Projection", "Quality", "Speed", "Screen", "Aspect ratio", "Recenter screen"};
        String[] values = {modeValue, qualityValue, speedValue, screenValue, aspectValue, null};
        for (int row = 0; row < MENU_ROWS; row++) {
            float top = CARD_ROW_TOP + row * CARD_ROW_HEIGHT;
            float cy = top + CARD_ROW_HEIGHT / 2;
            if (hover == MENU_IDS[row]) {
                mPaint.setStyle(Paint.Style.FILL);
                mPaint.setColor(0x22FFFFFF);
                canvas.drawRoundRect(new RectF(CARD.left + 16, top + 4, CARD.right - 16, top + CARD_ROW_HEIGHT - 4), 18, 18, mPaint);
            }
            mPaint.setColor(Color.WHITE);
            drawMenuIcon(canvas, MENU_IDS[row], CARD.left + 70, cy);
            mText.setTextSize(34);
            mText.setTextAlign(Paint.Align.LEFT);
            canvas.drawText(labels[row], CARD.left + 125, cy + 12, mText);
            if (values[row] != null) {
                mText.setTextSize(30);
                mText.setTextAlign(Paint.Align.RIGHT);
                mText.setColor(0xFFDDDDDD);
                canvas.drawText(values[row] + "  ›", CARD.right - 45, cy + 11, mText);
                mText.setColor(Color.WHITE);
            }
        }
    }

    private void drawQualityPage(Canvas canvas) {
        mPaint.setStyle(Paint.Style.FILL);
        mPaint.setColor(0xF2212121);
        canvas.drawRoundRect(CARD, 28, 28, mPaint);

        // Header: back arrow + title
        if (hover == QUALITY_BACK) {
            mPaint.setColor(0x22FFFFFF);
            canvas.drawRoundRect(new RectF(CARD.left + 16, LIST_HEADER_TOP, CARD.right - 16, LIST_HEADER_TOP + LIST_HEADER_HEIGHT), 18, 18, mPaint);
        }
        float hy = LIST_HEADER_TOP + LIST_HEADER_HEIGHT / 2;
        mText.setColor(Color.WHITE);
        mText.setTextSize(38);
        mText.setTextAlign(Paint.Align.LEFT);
        canvas.drawText("‹   " + (mRussian ? "Качество" : "Quality"), CARD.left + 45, hy + 13, mText);
        mPaint.setColor(0x33FFFFFF);
        canvas.drawRect(CARD.left + 30, LIST_TOP - 4, CARD.right - 30, LIST_TOP - 2, mPaint);

        String[] list = qualities;
        mText.setTextSize(32);
        for (int i = 0; i < list.length && i < LIST_ROWS * 2; i++) {
            RectF rect = qualityRowRect(i, list.length);
            if (hover == QUALITY_ITEM + i) {
                mPaint.setColor(0x22FFFFFF);
                canvas.drawRoundRect(rect, 16, 16, mPaint);
            }
            float cy = rect.centerY();
            if (i == selectedQuality) {
                // check mark
                mPaint.setColor(Color.WHITE);
                mPaint.setStyle(Paint.Style.STROKE);
                mPaint.setStrokeWidth(4.5f);
                mPaint.setStrokeCap(Paint.Cap.ROUND);
                mPaint.setStrokeJoin(Paint.Join.ROUND);
                mPath.reset();
                mPath.moveTo(rect.left + 22, cy);
                mPath.lineTo(rect.left + 32, cy + 10);
                mPath.lineTo(rect.left + 50, cy - 10);
                canvas.drawPath(mPath, mPaint);
                mPaint.setStyle(Paint.Style.FILL);
            }
            mText.setColor(i == selectedQuality ? Color.WHITE : 0xFFDDDDDD);
            CharSequence text = TextUtils.ellipsize(list[i], new android.text.TextPaint(mText), rect.width() - 80,
                    TextUtils.TruncateAt.END);
            canvas.drawText(text, 0, text.length(), rect.left + 68, cy + 11, mText);
        }
        mText.setColor(Color.WHITE);
    }

    private void drawMenuIcon(Canvas canvas, int id, float cx, float cy) {
        mPaint.setStrokeWidth(4);
        mPaint.setStrokeCap(Paint.Cap.ROUND);
        switch (id) {
            case MENU_SCREEN: // screen: a curved frame
                mPaint.setStyle(Paint.Style.STROKE);
                mPath.reset();
                mPath.moveTo(cx - 24, cy - 16);
                mPath.quadTo(cx, cy - 8, cx + 24, cy - 16);
                mPath.lineTo(cx + 24, cy + 16);
                mPath.quadTo(cx, cy + 8, cx - 24, cy + 16);
                mPath.close();
                canvas.drawPath(mPath, mPaint);
                break;
            case MENU_ASPECT: // aspect ratio: a frame with corner marks
                mPaint.setStyle(Paint.Style.STROKE);
                canvas.drawRoundRect(new RectF(cx - 25, cy - 17, cx + 25, cy + 17), 5, 5, mPaint);
                canvas.drawLine(cx - 15, cy - 7, cx - 15, cy + 1, mPaint);
                canvas.drawLine(cx - 15, cy - 7, cx - 7, cy - 7, mPaint);
                canvas.drawLine(cx + 15, cy + 7, cx + 15, cy - 1, mPaint);
                canvas.drawLine(cx + 15, cy + 7, cx + 7, cy + 7, mPaint);
                break;
            case MENU_QUALITY: // quality: sliders
                mPaint.setStyle(Paint.Style.STROKE);
                for (int i = -1; i <= 1; i++) {
                    float y = cy + i * 13;
                    canvas.drawLine(cx - 22, y, cx + 22, y, mPaint);
                }
                mPaint.setStyle(Paint.Style.FILL);
                canvas.drawRect(cx + 4, cy - 19, cx + 10, cy - 7, mPaint);
                canvas.drawRect(cx - 12, cy - 6, cx - 6, cy + 6, mPaint);
                canvas.drawRect(cx + 8, cy + 7, cx + 14, cy + 19, mPaint);
                break;
            case MENU_MODE: // projection: "3D" in a rounded box
                mPaint.setStyle(Paint.Style.STROKE);
                canvas.drawRoundRect(new RectF(cx - 26, cy - 19, cx + 26, cy + 19), 7, 7, mPaint);
                mText.setTextSize(22);
                mText.setTextAlign(Paint.Align.CENTER);
                mText.setFakeBoldText(true);
                canvas.drawText("3D", cx, cy + 8, mText);
                mText.setFakeBoldText(false);
                break;
            case MENU_SPEED: // speed: dashed circle with a play triangle
                mPaint.setStyle(Paint.Style.STROKE);
                mPaint.setPathEffect(new android.graphics.DashPathEffect(new float[] {9, 6}, 0));
                canvas.drawCircle(cx, cy, 22, mPaint);
                mPaint.setPathEffect(null);
                mPaint.setStyle(Paint.Style.FILL);
                mPath.reset();
                mPath.moveTo(cx - 7, cy - 11);
                mPath.lineTo(cx + 11, cy);
                mPath.lineTo(cx - 7, cy + 11);
                mPath.close();
                canvas.drawPath(mPath, mPaint);
                break;
            default: // recenter: target
                mPaint.setStyle(Paint.Style.STROKE);
                canvas.drawCircle(cx, cy, 16, mPaint);
                canvas.drawLine(cx, cy - 26, cx, cy - 8, mPaint);
                canvas.drawLine(cx, cy + 8, cx, cy + 26, mPaint);
                canvas.drawLine(cx - 26, cy, cx - 8, cy, mPaint);
                canvas.drawLine(cx + 8, cy, cx + 26, cy, mPaint);
                mPaint.setStyle(Paint.Style.FILL);
                canvas.drawCircle(cx, cy, 5, mPaint);
                break;
        }
    }

    boolean isRussian() {
        return mRussian;
    }

    static String formatTime(long ms) {
        if (ms < 0) {
            ms = 0;
        }
        long total = ms / 1000;
        long h = total / 3600;
        long m = (total / 60) % 60;
        long s = total % 60;
        return h > 0 ? String.format(java.util.Locale.US, "%d:%02d:%02d", h, m, s) :
                String.format(java.util.Locale.US, "%d:%02d", m, s);
    }
}
