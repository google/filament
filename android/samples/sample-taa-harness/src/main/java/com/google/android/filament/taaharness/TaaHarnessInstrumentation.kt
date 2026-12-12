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

import android.app.Activity
import android.app.Instrumentation
import android.content.Intent
import android.os.Bundle
import java.io.File

class TaaHarnessInstrumentation : Instrumentation() {
    private var arguments: Bundle? = null

    override fun onCreate(arguments: Bundle?) {
        super.onCreate(arguments)
        this.arguments = arguments
        start()
    }

    override fun onStart() {
        super.onStart()
        val rawArgs = arguments?.getString("args")
        val argsStr = if (rawArgs.isNullOrBlank()) "-b -a vulkan" else rawArgs
        val fixedPerfStr = arguments?.getString("fixed_perf") ?: "0"
        val fixedPerf = fixedPerfStr == "1" || fixedPerfStr.equals("true", ignoreCase = true)
        val preferInternal = arguments?.getString("storage")
            ?.equals("internal", ignoreCase = true) == true

        val internalFilesDir = targetContext.filesDir.apply { mkdirs() }
        var workDir = internalFilesDir
        var activity: MainActivity? = null
        var rc = 1
        var outputText = ""
        var resolvedOutput: File? = null

        try {
            workDir = TaaHarnessNative.ensureAssetsExtracted(targetContext, preferInternal)

            val launchIntent = Intent(targetContext, MainActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                putExtra("from_instrumentation", true)
            }
            activity = try {
                startActivitySync(launchIntent) as? MainActivity
            } catch (_: RuntimeException) {
                null
            }
            activity?.updateStatus(
                "Running: taa_harness $argsStr\nWorkDir: ${workDir.absolutePath}"
            )

            val parsedArgs = TaaHarnessNative.parseArgs(argsStr)
            resolvedOutput = resolveOutputPath(parsedArgs, workDir)
            val outCaptured = arrayOfNulls<String>(1)
            rc = TaaHarnessNative.nRunHarness(
                workDir.absolutePath,
                parsedArgs,
                fixedPerf,
                outCaptured
            )
            outputText = outCaptured[0] ?: ""
            activity?.updateStatus("$outputText\n[exit_code=$rc]")
        } catch (t: Throwable) {
            rc = 1
            outputText = "TaaHarnessInstrumentation error: ${t.javaClass.simpleName}: ${t.message}"
            activity?.updateStatus("$outputText\n[exit_code=$rc]")
        } finally {
            activity?.finish()
        }

        val summaryLine = buildString {
            append("[taa_harness exit_code=").append(rc)
            append(" working_dir=").append(workDir.absolutePath)
            append(" files_dir=").append(internalFilesDir.absolutePath)
            if (resolvedOutput != null) {
                append(" output_path=").append(resolvedOutput.absolutePath)
            }
            append(']')
        }

        // Report both working_dir (where relative -o/-d paths resolve via chdir) and
        // internal files_dir so host runners can inspect either path predictably.
        val results = Bundle().apply {
            putString(
                REPORT_KEY_STREAMRESULT,
                "\n$outputText\n$summaryLine\n"
            )
            putInt("exit_code", rc)
            putString("working_dir", workDir.absolutePath)
            putString("files_dir", internalFilesDir.absolutePath)
            if (resolvedOutput != null) {
                putString("output_path", resolvedOutput.absolutePath)
            }
        }
        finish(if (rc == 0) Activity.RESULT_OK else Activity.RESULT_CANCELED, results)
    }

    private fun resolveOutputPath(parsedArgs: Array<String>, workDir: File): File? {
        var rawPath: String? = null
        var i = 0
        while (i < parsedArgs.size) {
            val arg = parsedArgs[i]
            if (arg == "--") {
                break
            }
            when {
                arg == "-o" || arg == "--output" -> {
                    if (i + 1 < parsedArgs.size) {
                        rawPath = parsedArgs[i + 1]
                        i += 2
                        continue
                    }
                }
                arg.startsWith("--output=") -> {
                    rawPath = arg.substring("--output=".length)
                }
                arg.startsWith("-o") && arg.length > 2 -> {
                    rawPath = arg.substring(2)
                }
            }
            i++
        }
        if (rawPath.isNullOrBlank()) {
            return null
        }
        val candidate = File(rawPath)
        val resolved = if (candidate.isAbsolute) candidate else File(workDir, rawPath)
        return normalizeLexical(resolved)
    }

    private fun normalizeLexical(file: File): File {
        val parts = mutableListOf<String>()
        for (segment in file.absolutePath.split('/')) {
            when (segment) {
                "", "." -> Unit
                ".." -> if (parts.isNotEmpty()) {
                    parts.removeAt(parts.lastIndex)
                }
                else -> parts.add(segment)
            }
        }
        return File("/" + parts.joinToString("/"))
    }
}
