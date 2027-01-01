/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

package com.google.android.filament.taaharness

import android.content.Context
import android.content.res.AssetManager
import android.os.Environment
import java.io.File
import java.io.IOException

object TaaHarnessNative {
    init {
        System.loadLibrary("taa_harness")
    }

    @JvmStatic
    external fun nRunHarness(
        workingDir: String,
        args: Array<String>,
        fixedPerfMode: Boolean,
        outOutput: Array<String?>
    ): Int

    private val BUNDLED_ASSETS = listOf(
        "third_party/models/Fox/Fox.glb" to "third_party/models/Fox/Fox.glb",
        "third_party/models/BoomBox/BoomBox.glb" to "third_party/models/BoomBox/BoomBox.glb",
        "tools/taa/models/ArticulatedClockwork/ArticulatedClockwork.glb" to
            "tools/taa/models/ArticulatedClockwork/ArticulatedClockwork.glb",
        "tools/taa/models/SubpixelStar/SubpixelStar.glb" to
            "tools/taa/models/SubpixelStar/SubpixelStar.glb",
        "tools/taa/models/SSRReflection/SSRReflection.glb" to
            "tools/taa/models/SSRReflection/SSRReflection.glb",
        "ibl/parking_garage_2k/parking_garage_2k_ibl.ktx" to
            "assets/ibl/parking_garage_2k/parking_garage_2k_ibl.ktx",
        "ibl/parking_garage_2k/parking_garage_2k_skybox.ktx" to
            "assets/ibl/parking_garage_2k/parking_garage_2k_skybox.ktx",
        "ibl/parking_garage_2k/sh.txt" to "assets/ibl/parking_garage_2k/sh.txt"
    )

    @JvmOverloads
    @Synchronized
    fun ensureAssetsExtracted(context: Context, preferInternal: Boolean = false): File {
        // Always ensure internal files/ exists on fresh installs even with external storage.
        val internalFilesDir = context.filesDir
        if (!internalFilesDir.isDirectory) {
            internalFilesDir.mkdirs()
        }

        val assetManager = context.assets
        if (!preferInternal) {
            val externalDir = try {
                context.getExternalFilesDir(null)
            } catch (_: SecurityException) {
                null
            }
            if (externalDir != null && isWritableExternalDir(externalDir)) {
                try {
                    extractAssetsTo(externalDir, assetManager)
                    return externalDir
                } catch (_: IOException) {
                    // Fall back to internal filesDir if external storage fails mid-extraction.
                } catch (_: SecurityException) {
                    // Fall back to internal filesDir if external storage access is restricted.
                }
            }
        }

        extractAssetsTo(internalFilesDir, assetManager)
        return internalFilesDir
    }

    private fun isWritableExternalDir(dir: File): Boolean {
        val state = try {
            Environment.getExternalStorageState(dir)
        } catch (_: IllegalArgumentException) {
            return false
        } catch (_: SecurityException) {
            return false
        }
        if (state != Environment.MEDIA_MOUNTED) {
            return false
        }
        if (!dir.isDirectory && !dir.mkdirs()) {
            return false
        }
        var probe: File? = null
        return try {
            probe = File.createTempFile(".taa_write_probe_", ".tmp", dir)
            true
        } catch (_: IOException) {
            false
        } catch (_: SecurityException) {
            false
        } finally {
            try {
                probe?.delete()
            } catch (_: SecurityException) {
                // Ignore cleanup failure for write probe.
            }
        }
    }

    private fun extractAssetsTo(baseDir: File, assetManager: AssetManager) {
        if (!baseDir.isDirectory && !baseDir.mkdirs()) {
            throw IOException("Failed to create working directory: ${baseDir.absolutePath}")
        }
        for ((assetPath, destRelPath) in BUNDLED_ASSETS) {
            val destFile = File(baseDir, destRelPath)
            if (destFile.exists() && destFile.length() > 0L) {
                continue
            }
            val parent = destFile.parentFile
            if (parent != null && !parent.isDirectory && !parent.mkdirs()) {
                throw IOException("Failed to create asset directory: ${parent.absolutePath}")
            }
            val tempFile = File(parent ?: baseDir, "${destFile.name}.tmp")
            try {
                assetManager.open(assetPath).use { input ->
                    tempFile.outputStream().use { output ->
                        input.copyTo(output)
                    }
                }
                if (destFile.exists()) {
                    destFile.delete()
                }
                if (!tempFile.renameTo(destFile)) {
                    throw IOException(
                        "Failed to stage extracted asset ${tempFile.absolutePath} to " +
                            destFile.absolutePath
                    )
                }
            } catch (t: Throwable) {
                try {
                    tempFile.delete()
                } catch (_: SecurityException) {
                    // Preserve original extraction failure.
                }
                throw t
            }
        }
    }

    fun parseArgs(argsStr: String): Array<String> {
        val result = mutableListOf<String>()
        val current = StringBuilder()
        var inSingleQuote = false
        var inDoubleQuote = false
        for (ch in argsStr) {
            when {
                ch == '\'' && !inDoubleQuote -> inSingleQuote = !inSingleQuote
                ch == '"' && !inSingleQuote -> inDoubleQuote = !inDoubleQuote
                ch.isWhitespace() && !inSingleQuote && !inDoubleQuote -> {
                    if (current.isNotEmpty()) {
                        result.add(current.toString())
                        current.setLength(0)
                    }
                }
                else -> current.append(ch)
            }
        }
        if (current.isNotEmpty()) {
            result.add(current.toString())
        }
        return result.toTypedArray()
    }
}
