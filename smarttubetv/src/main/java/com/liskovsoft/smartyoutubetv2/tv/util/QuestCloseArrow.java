package com.liskovsoft.smartyoutubetv2.tv.util;

import android.content.res.ColorStateList;
import android.content.res.Resources;
import android.graphics.Color;
import android.os.Build.VERSION;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.TextView;

import com.liskovsoft.smartyoutubetv2.tv.R;

/**
 * Quest: pointer-friendly arrow buttons that close slide-in panels
 * (left = main menu, right = dialogs). Not focusable, so D-pad navigation is unaffected.
 */
public final class QuestCloseArrow {
    private static final Object TAG_ARROW = new Object();
    private static final int ARROW_SIZE_DP = 40;
    private static final int ARROW_PADDING_DP = 8;

    private QuestCloseArrow() {
    }

    /**
     * Right panel (dialogs): arrow pointing right at the end of the title bar.
     */
    public static void attachToDialogTitle(View fragmentView, View.OnClickListener onClose) {
        if (fragmentView == null) {
            return;
        }

        View container = fragmentView.findViewById(R.id.decor_title_container);

        if (!(container instanceof FrameLayout) || hasArrow((ViewGroup) container)) {
            return;
        }

        FrameLayout titleContainer = (FrameLayout) container;
        Resources res = titleContainer.getResources();
        int size = dp(res, ARROW_SIZE_DP);

        ImageView arrow = createArrow(titleContainer, R.drawable.ic_quest_arrow_right, onClose);

        View title = titleContainer.findViewById(R.id.decor_title);
        int titleHeight = size;
        int marginTop = 0;

        if (title != null && title.getLayoutParams() instanceof ViewGroup.MarginLayoutParams) {
            ViewGroup.MarginLayoutParams titleParams = (ViewGroup.MarginLayoutParams) title.getLayoutParams();
            if (titleParams.height > 0) {
                titleHeight = titleParams.height;
            }
            marginTop = titleParams.topMargin;
            // Don't let title text run under the arrow
            titleParams.setMarginEnd(titleParams.getMarginEnd() + size);
            title.setLayoutParams(titleParams);

            if (VERSION.SDK_INT >= 21 && title instanceof TextView) {
                arrow.setImageTintList(ColorStateList.valueOf(((TextView) title).getCurrentTextColor()));
            }
        }

        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(size, size, Gravity.END | Gravity.TOP);
        params.topMargin = marginTop + Math.max(0, (titleHeight - size) / 2);
        params.setMarginEnd(dp(res, 8));
        titleContainer.addView(arrow, params);
    }

    /**
     * Left panel (main menu): hamburger button in the top-left corner of the browse screen.
     * Stays visible whether the menu is shown or hidden; click toggles the menu.
     */
    public static HamburgerCrossDrawable attachMenuToggle(View browseView, View.OnClickListener onToggle) {
        if (!(browseView instanceof FrameLayout) || hasArrow((ViewGroup) browseView)) {
            return null;
        }

        FrameLayout root = (FrameLayout) browseView;
        Resources res = root.getResources();
        int size = dp(res, ARROW_SIZE_DP);

        ImageView button = createArrow(root, 0, onToggle);
        button.setContentDescription("Menu");
        HamburgerCrossDrawable icon = new HamburgerCrossDrawable(Color.WHITE);
        button.setImageDrawable(icon);

        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(size, size, Gravity.START | Gravity.TOP);
        // Same row as the search orb (title bar), left of it
        params.topMargin = dp(res, 36);
        params.setMarginStart(dp(res, 8));
        root.addView(button, params);

        if (VERSION.SDK_INT >= 21) {
            // Keep above the headers panel and the title bar
            button.setTranslationZ(dp(res, 100));
        }

        // UI scale depends on the window size, so align to the search orb's vertical center after each layout
        root.addOnLayoutChangeListener((v, l, t, r, b, ol, ot, or, ob) -> alignToSearchOrb(root, button));

        return icon;
    }

    private static void alignToSearchOrb(ViewGroup root, View button) {
        View orb = root.findViewById(R.id.search_orb);

        if (orb == null || !orb.isShown() || orb.getHeight() == 0) {
            return;
        }

        int[] rootPos = new int[2];
        int[] orbPos = new int[2];
        root.getLocationInWindow(rootPos);
        orb.getLocationInWindow(orbPos);

        FrameLayout.LayoutParams params = (FrameLayout.LayoutParams) button.getLayoutParams();
        int top = Math.max(0, orbPos[1] - rootPos[1] + (orb.getHeight() - params.height) / 2);
        int start = Math.max(0, (orbPos[0] - rootPos[0] - params.width) / 2); // centered in the free space left of the orb

        if (params.topMargin != top || params.getMarginStart() != start) {
            params.topMargin = top;
            params.setMarginStart(start);
            button.post(() -> button.setLayoutParams(params));
        }
    }

    private static ImageView createArrow(ViewGroup parent, int drawableResId, View.OnClickListener onClose) {
        Resources res = parent.getResources();
        ImageView arrow = new ImageView(parent.getContext());
        arrow.setTag(TAG_ARROW);
        arrow.setImageResource(drawableResId);
        arrow.setScaleType(ImageView.ScaleType.FIT_CENTER);
        int padding = dp(res, ARROW_PADDING_DP);
        arrow.setPadding(padding, padding, padding, padding);
        arrow.setFocusable(false);
        arrow.setFocusableInTouchMode(false);
        arrow.setClickable(true);
        arrow.setContentDescription("Close");
        arrow.setOnClickListener(onClose);

        // Hover/press highlight for the controller pointer
        TypedValue outValue = new TypedValue();
        if (parent.getContext().getTheme().resolveAttribute(android.R.attr.selectableItemBackgroundBorderless, outValue, true)) {
            arrow.setBackgroundResource(outValue.resourceId);
        }

        if (VERSION.SDK_INT >= 21) {
            arrow.setElevation(dp(res, 4));
        }

        return arrow;
    }

    private static boolean hasArrow(ViewGroup parent) {
        for (int i = 0; i < parent.getChildCount(); i++) {
            if (parent.getChildAt(i).getTag() == TAG_ARROW) {
                return true;
            }
        }

        return false;
    }

    private static int dp(Resources res, int dp) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, dp, res.getDisplayMetrics());
    }
}
