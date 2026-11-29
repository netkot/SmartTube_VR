package com.liskovsoft.smartyoutubetv2.tv.ui.mod.fragments;

import androidx.annotation.NonNull;
import androidx.recyclerview.widget.RecyclerView;

/**
 * Loading more items when the list is scrolled to its end without moving the selection.
 * The app loads the next page when one of the last items gets selected, but on VR headsets the list is often
 * scrolled by the thumbstick (touch mode) or dragged with the controller's ray: the selection stays at the top.
 */
public final class ScrollEndHelper {
    public interface Callback {
        /**
         * @param lastVisiblePosition adapter position of the last laid out item
         * @param itemCount items in the adapter
         */
        void onScrolled(int lastVisiblePosition, int itemCount);
    }

    private ScrollEndHelper() {
    }

    public static void attach(RecyclerView view, Callback callback) {
        if (view == null) {
            return;
        }
        view.addOnScrollListener(new RecyclerView.OnScrollListener() {
            @Override
            public void onScrolled(@NonNull RecyclerView recyclerView, int dx, int dy) {
                if (dx == 0 && dy == 0) {
                    return;
                }
                RecyclerView.Adapter<?> adapter = recyclerView.getAdapter();
                if (adapter == null || adapter.getItemCount() == 0) {
                    return;
                }
                int last = RecyclerView.NO_POSITION;
                for (int i = 0; i < recyclerView.getChildCount(); i++) {
                    last = Math.max(last, recyclerView.getChildAdapterPosition(recyclerView.getChildAt(i)));
                }
                if (last != RecyclerView.NO_POSITION) {
                    callback.onScrolled(last, adapter.getItemCount());
                }
            }
        });
    }
}
