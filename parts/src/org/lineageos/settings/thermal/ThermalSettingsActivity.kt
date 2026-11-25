/*
 * SPDX-FileCopyrightText: 2020 The LineageOS Project
 * SPDX-FileCopyrightText: 2025 Paranoid Android
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.settings.thermal

import android.os.Bundle
import org.lineageos.settings.utils.dlog
import com.android.settingslib.collapsingtoolbar.CollapsingToolbarBaseActivity

/** Main thermal settings activity. */
class ThermalSettingsActivity : CollapsingToolbarBaseActivity() {

    private lateinit var thermalUtils: ThermalUtils

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        supportFragmentManager
            .beginTransaction()
            .replace(
                com.android.settingslib.collapsingtoolbar.R.id.content_frame,
                ThermalSettingsFragment(),
                TAG
            )
            .commit()
        thermalUtils = ThermalUtils.getInstance(this)
        thermalUtils.syncProperties()
        thermalUtils.startService()
    }

    override fun onBackPressed() {
        super.onBackPressed()
        dlog(TAG, "onBackPressed()")
        finish()
    }

    companion object {
        private const val TAG = "thermal"
    }
}
