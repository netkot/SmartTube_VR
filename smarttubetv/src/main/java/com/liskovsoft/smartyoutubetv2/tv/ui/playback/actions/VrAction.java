package com.liskovsoft.smartyoutubetv2.tv.ui.playback.actions;

import android.content.Context;
import androidx.core.content.ContextCompat;
import androidx.leanback.widget.Action;
import com.liskovsoft.smartyoutubetv2.tv.R;

/**
 * Quest: switch the current video to the immersive (VR) player.
 */
public class VrAction extends Action {
    public VrAction(Context context) {
        super(R.id.action_vr);
        setIcon(ContextCompat.getDrawable(context, R.drawable.action_vr));
        setLabel1("VR");
    }
}
