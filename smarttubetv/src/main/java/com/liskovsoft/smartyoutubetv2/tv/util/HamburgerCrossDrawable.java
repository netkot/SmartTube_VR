package com.liskovsoft.smartyoutubetv2.tv.util;

import android.animation.ValueAnimator;
import android.graphics.Canvas;
import android.graphics.ColorFilter;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.view.animation.DecelerateInterpolator;

/**
 * Quest: menu icon that morphs from a hamburger (three lines) into a cross.
 * progress 0 = hamburger (menu hidden), 1 = cross (menu shown).
 */
public class HamburgerCrossDrawable extends Drawable {
    private static final long DURATION_MS = 250;
    private final Paint mPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private float mProgress;
    private ValueAnimator mAnimator;

    public HamburgerCrossDrawable(int color) {
        mPaint.setColor(color);
        mPaint.setStyle(Paint.Style.STROKE);
        mPaint.setStrokeCap(Paint.Cap.ROUND);
    }

    public void setOpen(boolean open, boolean animate) {
        float target = open ? 1f : 0f;

        if (mAnimator != null) {
            mAnimator.cancel();
            mAnimator = null;
        }

        if (!animate) {
            setProgress(target);
            return;
        }

        if (mProgress == target) {
            return;
        }

        mAnimator = ValueAnimator.ofFloat(mProgress, target);
        mAnimator.setDuration((long) (DURATION_MS * Math.abs(target - mProgress)));
        mAnimator.setInterpolator(new DecelerateInterpolator());
        mAnimator.addUpdateListener(a -> setProgress((float) a.getAnimatedValue()));
        mAnimator.start();
    }

    public boolean isAnimating() {
        return mAnimator != null && mAnimator.isRunning();
    }

    private void setProgress(float progress) {
        mProgress = progress;
        invalidateSelf();
    }

    @Override
    public void draw(Canvas canvas) {
        Rect b = getBounds();
        // Icon area: material 24dp grid with 18dp-wide lines (3..21), lines at 6/12/18
        float unit = Math.min(b.width(), b.height()) / 24f;
        float cx = b.exactCenterX();
        float cy = b.exactCenterY();
        float halfLen = 9f * unit;
        float gap = 6f * unit;
        float p = mProgress;

        mPaint.setStrokeWidth(2f * unit);

        // Middle line fades and shrinks
        if (p < 1f) {
            int alpha = mPaint.getAlpha();
            mPaint.setAlpha((int) (alpha * (1f - p)));
            float len = halfLen * (1f - p);
            canvas.drawLine(cx - len, cy, cx + len, cy, mPaint);
            mPaint.setAlpha(alpha);
        }

        // Cross arms are slightly shorter than the hamburger lines (diagonal of a 14dp square)
        float armHalf = halfLen - (halfLen - 7.5f * unit) * p;

        drawArm(canvas, cx, cy - gap * (1f - p), armHalf, 45f * p);
        drawArm(canvas, cx, cy + gap * (1f - p), armHalf, -45f * p);
    }

    private void drawArm(Canvas canvas, float x, float y, float halfLen, float degrees) {
        canvas.save();
        canvas.rotate(degrees, x, y);
        canvas.drawLine(x - halfLen, y, x + halfLen, y, mPaint);
        canvas.restore();
    }

    @Override
    public void setAlpha(int alpha) {
        mPaint.setAlpha(alpha);
        invalidateSelf();
    }

    @Override
    public void setColorFilter(ColorFilter colorFilter) {
        mPaint.setColorFilter(colorFilter);
        invalidateSelf();
    }

    @Override
    public int getOpacity() {
        return PixelFormat.TRANSLUCENT;
    }
}
