package com.termux.x11.utils;

import static android.os.Build.VERSION.SDK_INT;
import static java.nio.charset.StandardCharsets.UTF_8;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Rect;
import android.graphics.Region;
import android.os.Build.VERSION_CODES;
import android.graphics.drawable.ColorDrawable;
import android.util.AttributeSet;
import android.view.LayoutInflater;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;

import android.widget.Button;
import android.widget.EditText;

import androidx.annotation.NonNull;
import androidx.viewpager.widget.PagerAdapter;
import androidx.viewpager.widget.ViewPager;

import com.termux.x11.extrakeys.ExtraKeysView;
import com.termux.x11.MainActivity;
import com.termux.x11.R;

public class X11ToolbarViewPager {
    /** A pager which is see-through only where there is a picture behind it to be seen. */
    public static class Pager extends ViewPager {
        private final Rect picture = new Rect();
        private float opacity = 1.f;

        public Pager(@NonNull Context context, AttributeSet attrs) {
            super(context, attrs);
        }

        /** {@code rect} is given in the coordinates of this view. */
        public void setPicture(Rect rect) {
            if (picture.equals(rect))
                return;

            picture.set(rect);
            invalidate();
        }

        public void setOpacity(float value) {
            if (opacity == value)
                return;

            opacity = value;
            invalidate();
        }

        @Override
        @SuppressWarnings("deprecation")
        public void draw(@NonNull Canvas canvas) {
            if (opacity >= 1.f) {
                super.draw(canvas);
                return;
            }

            Rect backed = new Rect(picture);
            backed.offset(getScrollX(), getScrollY());

            int count = canvas.save();
            canvas.clipRect(backed);
            canvas.saveLayerAlpha(backed.left, backed.top, backed.right, backed.bottom, Math.round(opacity * 255));
            super.draw(canvas);
            canvas.restoreToCount(count);

            count = canvas.save();
            if (SDK_INT >= VERSION_CODES.O)
                canvas.clipOutRect(backed);
            else
                canvas.clipRect(backed, Region.Op.DIFFERENCE);
            super.draw(canvas);
            canvas.restoreToCount(count);
        }
    }

    public static class PageAdapter extends PagerAdapter {

        final MainActivity mActivity;
        private final View.OnKeyListener mEventListener;

        public PageAdapter(MainActivity activity, View.OnKeyListener listen) {
            this.mActivity = activity;
            this.mEventListener = listen;
        }

        @Override
        public int getCount() {
            return 2;
        }

        @Override
        public boolean isViewFromObject(@NonNull View view, @NonNull Object object) {
            return view == object;
        }

        @SuppressLint("ClickableViewAccessibility")
        @NonNull
        @Override
        public Object instantiateItem(@NonNull ViewGroup collection, int position) {
            LayoutInflater inflater = LayoutInflater.from(mActivity);
            View layout;
            if (position == 0) {
                layout = inflater.inflate(R.layout.lorie_view_terminal_toolbar_extra_keys, collection, false);
                ExtraKeysView extraKeysView = (ExtraKeysView) layout;
                mActivity.mExtraKeys = new TermuxX11ExtraKeys(mEventListener, mActivity, extraKeysView);
                extraKeysView.reload();
                extraKeysView.setOnHoverListener((v, e) -> true);
                extraKeysView.setOnGenericMotionListener((v, e) -> true);
            } else {
                layout = inflater.inflate(R.layout.lorie_view_terminal_toolbar_text_input, collection, false);
                final EditText editText = layout.findViewById(R.id.terminal_toolbar_text_input);
                final Button back = layout.findViewById(R.id.terminal_toolbar_back_button);

                editText.setOnEditorActionListener((v, actionId, event) -> {
                    String textToSend = editText.getText().toString();
                    if (textToSend.isEmpty()) textToSend = "\n";
                    mActivity.getLorieView().sendTextEvent(textToSend.getBytes(UTF_8));

                    editText.setText("");
                    return true;
                });

                if (SDK_INT >= VERSION_CODES.O)
                    editText.setOnCapturedPointerListener((v2, e2) -> {
                        mActivity.setCapturingEnabled(false);
                        return false;
                    });

                back.setOnClickListener(v -> mActivity.getTerminalToolbarViewPager().setCurrentItem(0, true));
                back.setTextColor(0xFFFFFFFF);
                back.setPadding(0, 0, 0, 0);
                back.setBackground(new ColorDrawable(Color.BLACK) {
                    public boolean isStateful() {
                        return true;
                    }
                    public boolean hasFocusStateSpecified() {
                        return true;
                    }
                });
                back.setOnTouchListener((view, event) -> {
                    switch (event.getAction()) {
                        case MotionEvent.ACTION_DOWN:
                            view.setBackgroundColor(0xFF7F7F7F);
                            break;

                        case MotionEvent.ACTION_UP:
                        case MotionEvent.ACTION_CANCEL:
                            view.setBackgroundColor(0x00000000);
                            break;
                    }
                    return false;
                });
            }
            collection.addView(layout);
            return layout;
        }

        @Override
        public void destroyItem(@NonNull ViewGroup collection, int position, @NonNull Object view) {
            collection.removeView((View) view);
        }
    }

    public static class OnPageChangeListener extends ViewPager.SimpleOnPageChangeListener {
        final MainActivity act;

        public OnPageChangeListener(MainActivity activity) {
            this.act = activity;
        }

        @Override
        public void onPageSelected(int position) {
            if (position == 0) {
                act.getLorieView().requestFocus();
            } else {
                final EditText editText = act.getTerminalToolbarViewPager().findViewById(R.id.terminal_toolbar_text_input);
                if (editText != null) editText.requestFocus();
            }
        }
    }
}
