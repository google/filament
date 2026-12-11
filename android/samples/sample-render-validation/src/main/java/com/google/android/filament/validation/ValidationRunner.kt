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

package com.google.android.filament.validation

import android.content.Context
import android.graphics.Bitmap
import android.util.Log
import com.google.android.filament.Colors
import com.google.android.filament.utils.AutomationEngine
import com.google.android.filament.utils.ImageDiff
import com.google.android.filament.utils.ModelViewer
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.nio.ByteBuffer

class ValidationRunner(
    private val context: Context,
    private val surfaceView: android.view.SurfaceView,
    private val config: RenderTestConfig,
    private val resultManager: ValidationResultManager,
    private val backendFilter: String = "both" // "gles", "vulkan", or "both"
) {

    private var currentState = State.IDLE
    private var currentTestIndex = 0
    private var currentModelIndex = 0
    private var currentEngine: AutomationEngine? = null
    private var currentTestConfig: TestConfig? = null
    private var currentModelName: String? = null
    private var currentBackend: String? = null

    private var frameCounter = 0
    private var suiteStartTime: Long = 0
    private var modelViewer: ModelViewer? = null
    @Volatile
    private var runCounter = 0
    @Volatile
    private var comparisonThread: Thread? = null

    private fun isRunActive(expectedRun: Int): Boolean = runCounter == expectedRun

    private val sortedTests: List<Pair<TestConfig, String>> by lazy {
        val filtered = config.tests.filter {
            when (backendFilter) {
                "gles" -> it.backend == "opengl"
                "vulkan" -> it.backend == "vulkan"
                else -> true
            }
        }

        val expanded = mutableListOf<Pair<TestConfig, String>>()
        filtered.forEach { test ->
            test.models.forEach { model ->
                expanded.add(test to model)
            }
        }

        // Sort by backend then model. This tries to minimize the number of times we need to
        // recreate the Engine, and then the ModelViewer.
        val sorted = expanded.sortedWith(compareBy({ it.first.backend }, { it.second }))

        val filter = testFilter
        if (filter != null && filter.count { it == '.' } == 2) {
            val parts = filter.split(".")
            val nameRegex = ("^" + parts[0].replace("*", ".*") + "$").toRegex()
            val backendRegex = ("^" + parts[1].replace("*", ".*") + "$").toRegex()
            val modelRegex = ("^" + parts[2].replace("*", ".*") + "$").toRegex()

            sorted.filter { (test, model) ->
                val testBackend = test.backend ?: "opengl"
                test.name.matches(nameRegex) && testBackend.matches(backendRegex) && model.matches(modelRegex)
            }
        } else {
            sorted
        }
    }

    enum class State {
        IDLE,
        WAITING_FOR_RESOURCES,
        WARMUP,
        RUNNING_TEST
    }

    interface Callback {
        fun onTestProgress(current: Int, total: Int)
        fun onTestFinished(result: ValidationResult)
        fun onAllTestsFinished()
        fun onStatusChanged(status: String)
        fun onImageResult(type: String, bitmap: Bitmap)
        fun onModelViewerRecreated(modelViewer: ModelViewer?)
    }

    var callback: Callback? = null
    var generateGoldens: Boolean = false
    var testFilter: String? = null

    fun start() {
        runCounter++
        if (sortedTests.isEmpty()) {
            currentState = State.IDLE
            callback?.onAllTestsFinished()
            return
        }
        suiteStartTime = System.currentTimeMillis()
        currentBackend = null
        currentTestIndex = 0
        runTest(sortedTests[0])
    }

    private fun runTest(testPair: Pair<TestConfig, String>) {
        callback?.onTestProgress(currentTestIndex, sortedTests.size)
        val (test, modelName) = testPair
        currentTestConfig = test

        if (currentBackend != test.backend) {
            currentBackend = test.backend
            callback?.onStatusChanged("Switching to backend: ${test.backend}")
            recreateEngine(test.backend)
            // After recreation, we need to reload the model
            currentModelName = null
        }

        startModel(modelName)
    }

    private fun destroyAutomationEngine() {
        val engine = currentEngine ?: return
        currentEngine = null
        modelViewer?.let { mv ->
            mv.view.colorGrading = null
            engine.destroy(mv.engine, mv.scene)
        }
    }

    public fun cleanup() {
        // When the runner ends, we need to destroy the resources to ensure that they are free for
        // another run.
        runCounter++
        currentState = State.IDLE
        // Wait for an in-flight comparison so that it cannot write output images once a new run
        // has started. It observes the runCounter change and stops at its next check.
        comparisonThread?.join()
        comparisonThread = null
        destroyAutomationEngine()
        modelViewer?.destroy()
        modelViewer = null
    }

    private fun recreateEngine(backendName: String) {
        val backend = when (backendName.lowercase()) {
            "vulkan" -> com.google.android.filament.Engine.Backend.VULKAN
            else -> com.google.android.filament.Engine.Backend.OPENGL
        }

        // ModelViewer's detach listener will handle engine destruction when surface is detached,
        // but here we are still using the same surface. We need a way to swap the engine.
        // The easiest way is to recreate ModelViewer with a new Engine.
        destroyAutomationEngine()
        modelViewer?.destroy()

        val engine = com.google.android.filament.Engine.create(backend)

        resultManager.addGpuDriverInfo(backendName, com.google.android.filament.utils.DeviceUtils.getGpuDriverInfo(engine))

        // Setting the camera manipulator to null enables changing the camera outside of ModelViewer
        val newModelViewer = ModelViewer(surfaceView, engine, manipulator=null)
        newModelViewer.autoPlayAnimations = false

        // Update the reference in MainActivity (via callback)
        callback?.onModelViewerRecreated(newModelViewer)
        modelViewer = newModelViewer
    }

    private fun startModel(modelName: String) {
        if (currentModelName == modelName) {
            Log.i("ValidationRunner", "Reusing model $modelName")
            callback?.onStatusChanged("Reusing $modelName for ${currentTestConfig?.name} (${currentTestConfig?.backend})")

            modelViewer?.resetToDefaultState()

            frameCounter = 0
            currentState = State.WARMUP
            return
        }

        currentModelName = modelName
        val modelPath = config.models[modelName]
        if (modelPath == null) {
            Log.e("ValidationRunner", "Model $modelName not found")
            nextTest()
            return
        }
        callback?.onStatusChanged("Loading $modelName for ${currentTestConfig?.name} (${currentTestConfig?.backend})")

        // Load model on main thread (required by ModelViewer)
        loadModel(modelPath)
    }

    private fun loadModel(path: String) {
        // Assume called on Main Thread
        modelViewer?.destroyModel()
        try {
            Log.i("ValidationRunner", "Reading model file: $path")
            val bytes = File(path).readBytes()
            Log.i("ValidationRunner", "Loading GLB buffer... (${bytes.size} bytes)")
            val buffer = ByteBuffer.wrap(bytes)
            modelViewer?.loadModelGlb(buffer)
            Log.i("ValidationRunner", "Model loaded.")
            modelViewer?.transformToUnitCube()
            currentState = State.WAITING_FOR_RESOURCES
            frameCounter = 0
            Log.i("ValidationRunner", "State set to WAITING_FOR_RESOURCES")
        } catch (e: Exception) {
            Log.e("ValidationRunner", "Failed to load $path", e)
            nextTest()
        }
    }

    fun onFrame(frameTimeNanos: Long) {
        when (currentState) {
            State.IDLE -> {}
            State.WAITING_FOR_RESOURCES -> {
                modelViewer?.let { mv ->
                    val progress = mv.progress
                    if (progress >= 1.0f) {
                        Log.i("ValidationRunner", "Resources loaded. Starting warmup.")
                        frameCounter = 0
                        currentState = State.WARMUP
                    }
                }
            }
            State.WARMUP -> {
                frameCounter++
                if (frameCounter > 1) { // 1 frames warmup
                    startAutomation()
                }
            }
            State.RUNNING_TEST -> {
                currentEngine?.let { engine ->
                    modelViewer?.let { mv ->
                        // Tick
                        val deltaTime = 1.0f / 60.0f
                        engine.tick(mv.engine, buildViewerContent(mv), deltaTime)
                        mv.view.colorGrading = engine.getColorGrading(mv.engine)

                        applyAnimation(mv, currentTestConfig!!.rendering)

                        frameCounter++
                        if (engine.shouldClose()) {
                            Log.i("ValidationRunner", "Finishing test (frames: $frameCounter)")
                            // Test finished (for this spec)
                            currentState = State.IDLE
                            captureAndCompare()
                        }
                    }
                }
            }
        }
    }

    private fun applyAnimation(mv: com.google.android.filament.utils.ModelViewer, rendering: JSONObject) {
        val animator = mv.animator ?: return
        if (animator.animationCount == 0) return

        var enabled = false
        var time = 0.0f

        if (rendering.has("animation")) {
            val anim = rendering.optJSONObject("animation")
            if (anim != null) {
                enabled = anim.optBoolean("enabled", false)
                time = anim.optDouble("time", 0.0).toFloat()
            }
        } else {
            enabled = rendering.optBoolean("animation.enabled", false)
            time = rendering.optDouble("animation.time", 0.0).toFloat()
        }

        if (enabled) {
            animator.applyAnimation(0, time)
            animator.updateBoneMatrices()
        }
    }

    private fun buildViewerContent(mv: ModelViewer): AutomationEngine.ViewerContent {
        return AutomationEngine.ViewerContent().apply {
            view = mv.view
            renderer = mv.renderer
            scene = mv.scene
            lightManager = mv.engine.lightManager
            sunlight = mv.light
            indirectLight = mv.scene.indirectLight
        }
    }

    /**
     * The AutomationEngine drives the ModelViewer sun (see [buildViewerContent]) and applies its
     * own LightSettings defaults to it, which differ from the sun that ModelViewer creates. Put
     * the ModelViewer sun values first in the spec so that a config that does not set them renders
     * with the ModelViewer sun. The AutomationEngine applies "base" keys in order, so any sunlight
     * value set by the config, flat or nested, comes later and wins.
     */
    private fun withModelViewerSunDefaults(rendering: JSONObject): JSONObject {
        // Keep these in sync with the sun built in the ModelViewer constructor.
        val color = Colors.cct(6_500.0f, null)
        val spec = JSONObject()
        spec.put("lighting.sunlight.direction", JSONArray(listOf(0.0, -1.0, 0.0)))
        spec.put("lighting.sunlight.color",
                JSONArray(listOf(color[0].toDouble(), color[1].toDouble(), color[2].toDouble())))
        spec.put("lighting.sunlight.intensity", 100_000.0)
        val keys = rendering.keys()
        while (keys.hasNext()) {
            val k = keys.next()
            spec.put(k, rendering.get(k))
        }
        return spec
    }

    private fun startAutomation() {
        destroyAutomationEngine()
        val test = currentTestConfig!!
        val specJson = JSONObject()
        specJson.put("name", test.name)
        specJson.put("base", withModelViewerSunDefaults(test.rendering))
        val fullSpec = "[${specJson.toString()}]"

        val engine = AutomationEngine(fullSpec)
        currentEngine = engine
        val options = AutomationEngine.Options()
        options.sleepDuration = 0.0f // Minimal sleep, let frames drive it
        options.minFrameCount = 15 // Ensure enough frames pass for temporal accumulation
        engine.setOptions(options)

        // Use batch mode to ensure shouldClose() works reliably
        engine.startBatchMode()
        engine.signalBatchMode() // Start immediately

        // Apply settings (including ColorGrading and animation) before the first test frame is
        // rendered, and clear frame history afterwards so temporal effects do not inherit
        // pre-test frames.
        modelViewer?.let { mv ->
            engine.tick(mv.engine, buildViewerContent(mv), 0.0f)
            mv.view.colorGrading = engine.getColorGrading(mv.engine)
            applyAnimation(mv, test.rendering)
            mv.view.clearFrameHistory(mv.engine)
        }

        frameCounter = 0
        currentState = State.RUNNING_TEST
    }


    private fun captureAndCompare() {
        val expectedRun = runCounter
        callback?.onStatusChanged("Comparing ${currentTestConfig?.name} (${currentTestConfig?.backend})...")
        if (!isRunActive(expectedRun)) {
            return
        }
        modelViewer?.debugGetNextFrameCallback { bitmap ->
            compareCapturedImage(bitmap, expectedRun)
        }
    }

    private fun compareCapturedImage(bitmap: Bitmap, expectedRun: Int) {
         if (!isRunActive(expectedRun)) {
             bitmap.recycle()
             return
         }
         val testConfig = currentTestConfig ?: run {
             bitmap.recycle()
             return
         }
         val modelName = currentModelName ?: run {
             bitmap.recycle()
             return
         }
         val testName = testConfig.name
         val backend = testConfig.backend
         val testFullName = "${testName}.${backend}.${modelName}"
         val shouldGenerateGoldens = generateGoldens
         val tolJson = (testConfig.tolerance ?: JSONObject()).toString()

         // Golden path
         val modelFile = File(config.models.get(modelName)!!)
         val modelParent = modelFile.parentFile!!

         // Search for golden in:
         // 1. ../golden/ (standard structure)
         // 2. ../goldens/ (exported structure, sibling of models)
         // 3. ./goldens/ (backup)

         val searchPaths = mutableListOf<File>()
         modelParent.parentFile?.let {
             searchPaths.add(it.resolve("golden"))
             searchPaths.add(it.resolve("goldens"))
         }
         searchPaths.add(modelParent.resolve("goldens"))

         var goldenFile: File? = null
         for (path in searchPaths) {
             val f = path.resolve("${testFullName}.png")
             if (f.exists()) {
                 goldenFile = f
                 break
             }
         }

         if (goldenFile != null) {
             Log.i("ValidationRunner", "Found golden at ${goldenFile.absolutePath}")
         } else {
             Log.w("ValidationRunner", "Golden not found for $testFullName. Searched in: ${searchPaths.joinToString { it.absolutePath }}")
         }

         val worker = Thread {
             // Bitmaps owned by this comparison. They are recycled in the finally block below,
             // unless ownership is handed to the main-thread runnable that reports the result.
             val ownedBitmaps = mutableListOf(bitmap)
             var handedOff = false
             try {
                if (!isRunActive(expectedRun)) {
                    return@Thread
                }
                val flipped = bitmap

                var passed = false
                var diffMetric = 0f

                // Images and status reported on the main thread together with the result, so
                // that a cancelled run cannot update the UI.
                val images = mutableListOf<Pair<String, Bitmap>>()
                var status: String? = null

                if (shouldGenerateGoldens) {
                    val targetGolden = goldenFile ?: modelParent.parentFile?.resolve("golden/${testFullName}.png") ?: File(modelParent, "golden/${testFullName}.png")
                    if (!isRunActive(expectedRun)) {
                        return@Thread
                    }
                    targetGolden.parentFile?.mkdirs()
                    FileOutputStream(targetGolden).use { out ->
                        flipped.compress(Bitmap.CompressFormat.PNG, 100, out)
                    }
                    passed = true // Generating goldens always passes if successful
                    images.add("Rendered" to flipped)
                    status = "Golden generated"
                } else if (goldenFile != null && goldenFile.exists()) {
                    val golden = android.graphics.BitmapFactory.decodeFile(goldenFile.absolutePath)
                    if (golden != null) {
                        ownedBitmaps.add(golden)
                        if (!isRunActive(expectedRun)) {
                            return@Thread
                        }
                        val result = ImageDiff.compare(golden, flipped, tolJson, null)
                        passed = (result.status == ImageDiff.Result.Status.PASSED)
                        diffMetric = result.failingPixelCount.toFloat()

                        val diffImg = result.diffImage
                        if (diffImg != null) {
                            ownedBitmaps.add(diffImg)
                        }
                        var alphaDiffImg: Bitmap? = null
                        if (!passed && diffImg != null) {
                            val width = diffImg.width
                            val height = diffImg.height
                            val pixels = IntArray(width * height)
                            diffImg.getPixels(pixels, 0, width, 0, 0, width, height)

                            var hasAlphaDiff = false
                            val alphaPixels = IntArray(width * height)

                            for (i in pixels.indices) {
                                val color = pixels[i]

                                val a = android.graphics.Color.alpha(color)
                                val r = android.graphics.Color.red(color)
                                val g = android.graphics.Color.green(color)
                                val b = android.graphics.Color.blue(color)

                                if (a > 0) {
                                    hasAlphaDiff = true
                                }

                                // Map alpha diff to grayscale RGB
                                alphaPixels[i] = android.graphics.Color.argb(255, a, a, a)

                                // Force main diff image alpha to 255
                                pixels[i] = android.graphics.Color.argb(255, r, g, b)
                            }

                            // Apply updated pixels to diff image
                            diffImg.setPixels(pixels, 0, width, 0, 0, width, height)

                            // The C++ ImageDiff code sets isPremultiplied to false so Android
                            // doesn't erase RGB diff values when Alpha diff is 0. However, Android's
                            // Canvas will crash if we try to draw a non-premultiplied bitmap.
                            // Since we just forced all alpha values to 255 (fully opaque) in the
                            // loop above, we can safely mark it as premultiplied again here.
                            diffImg.isPremultiplied = true

                            if (hasAlphaDiff) {
                                val alphaImg = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888).apply {
                                    setPixels(alphaPixels, 0, width, 0, 0, width, height)
                                }
                                ownedBitmaps.add(alphaImg)
                                alphaDiffImg = alphaImg
                            }
                        }

                        images.add("Rendered" to flipped)
                        images.add("Golden" to golden)

                        if (!passed && diffImg != null) {
                            images.add("Diff" to diffImg)
                            if (!isRunActive(expectedRun)) {
                                return@Thread
                            }
                            resultManager.saveImage("${testFullName}_diff", diffImg)

                            if (alphaDiffImg != null) {
                                images.add("Alpha Diff" to alphaDiffImg)
                                if (!isRunActive(expectedRun)) {
                                    return@Thread
                                }
                                resultManager.saveImage("${testFullName}_alpha_diff", alphaDiffImg)
                            }
                        }
                    } else {
                        images.add("Rendered" to flipped)
                        status = "Failed to load golden"
                    }
                } else {
                    Log.w("ValidationRunner", "Golden not found: ${goldenFile?.absolutePath}")
                    images.add("Rendered" to flipped)
                    status = "Golden not found"
                }

                if (!isRunActive(expectedRun)) {
                    return@Thread
                }
                // Save output
                resultManager.saveImage(testFullName, flipped)

                val result = ValidationResult(testFullName, passed, diffMetric, goldenFile?.absolutePath)

                if (!isRunActive(expectedRun)) {
                    return@Thread
                }
                val resultBitmaps = ownedBitmaps.toList()
                handedOff = android.os.Handler(android.os.Looper.getMainLooper()).post {
                    try {
                        if (!isRunActive(expectedRun)) {
                            return@post
                        }
                        images.forEach { (type, image) -> callback?.onImageResult(type, image) }
                        status?.let { callback?.onStatusChanged(it) }
                        resultManager.addResult(result)
                        callback?.onTestFinished(result)
                        nextTest(expectedRun)
                    } finally {
                        resultBitmaps.forEach { it.recycle() }
                    }
                }

             } catch (e: Throwable) {
                 Log.e("ValidationRunner", "Comparison failed", e)
                 if (isRunActive(expectedRun)) {
                     android.os.Handler(android.os.Looper.getMainLooper()).post {
                         if (isRunActive(expectedRun)) {
                             nextTest(expectedRun)
                         }
                     }
                 }
             } finally {
                 if (!handedOff) {
                     ownedBitmaps.forEach { it.recycle() }
                 }
             }
         }
         comparisonThread = worker
         worker.start()
    }

    private fun nextTest(expectedRun: Int = runCounter) {
        if (!isRunActive(expectedRun)) {
            return
        }
        destroyAutomationEngine()
        currentTestIndex++
        if (currentTestIndex < sortedTests.size) {
            runTest(sortedTests[currentTestIndex])
        } else {
            currentState = State.IDLE

            val totalTimeMs = System.currentTimeMillis() - suiteStartTime

            resultManager.finalizeResults(totalTimeMs)
            callback?.onAllTestsFinished()
        }
    }
}
