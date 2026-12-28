package com.termux.x11.utils;

import android.content.Context;
import android.util.AttributeSet;

import androidx.annotation.NonNull;
import androidx.preference.PreferenceViewHolder;
import androidx.preference.SwitchPreferenceCompat;

/** A switch which can tell why it is disabled when it is tapped. */
public class ExplainingSwitchPreference extends SwitchPreferenceCompat {
    private Runnable explanation;

    public ExplainingSwitchPreference(@NonNull Context context, AttributeSet attrs) {
        super(context, attrs);
    }

    public void setExplanation(Runnable explanation) {
        this.explanation = explanation;
    }

    @Override
    public void onBindViewHolder(@NonNull PreferenceViewHolder holder) {
        super.onBindViewHolder(holder);
        if (!isEnabled() && explanation != null) {
            holder.itemView.setEnabled(true);
            holder.itemView.setClickable(true);
            holder.itemView.setOnClickListener(v -> explanation.run());
        }
    }
}
