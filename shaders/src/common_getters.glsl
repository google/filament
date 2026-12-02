//------------------------------------------------------------------------------
// Common Helpers
//------------------------------------------------------------------------------

/**
 * Index of the eye being rendered, starting at 0.
 * @public-api
 */
int getEyeIndex() {
#if defined(VARIANT_HAS_STEREO) && defined(FILAMENT_STEREO_INSTANCED)
    return instance_index % CONFIG_STEREO_EYE_COUNT;
#elif defined(VARIANT_HAS_STEREO) && defined(FILAMENT_STEREO_MULTIVIEW)

#   if defined(TARGET_VULKAN_ENVIRONMENT) || defined(FILAMENT_MAT_UIR)
    return int(gl_ViewIndex);
#   else
    // gl_ViewID_OVR is of uint type, which needs an explicit conversion.
    return int(gl_ViewID_OVR);
#   endif // TARGET_VULKAN_ENVIRONMENT || FILAMENT_MAT_UIR

#endif
    return 0;
}

//------------------------------------------------------------------------------
// Uniforms access
//------------------------------------------------------------------------------

/** @public-api */
highp mat4 getViewFromWorldMatrix() {
    return frameUniforms.viewFromWorldMatrix;
}

/** @public-api */
highp mat4 getWorldFromViewMatrix() {
    return frameUniforms.worldFromViewMatrix;
}

/** @public-api */
highp mat4 getClipFromViewMatrix() {
    return frameUniforms.clipFromViewMatrix;
}

/** @public-api */
highp mat4 getViewFromClipMatrix() {
    return frameUniforms.viewFromClipMatrix;
}

#if MATERIAL_FEATURE_LEVEL > 0
/** @public-api */
highp mat4 getEyeFromViewMatrix() {
    return frameUniforms.eyeFromViewMatrix[getEyeIndex()];
}

/** @public-api */
highp mat4 getEyeFromViewMatrix(int eyeIndex) {
    return frameUniforms.eyeFromViewMatrix[eyeIndex];
}
#endif // MATERIAL_FEATURE_LEVEL > 0

/** @public-api */
highp mat4 getClipFromWorldMatrix() {
    return frameUniforms.clipFromWorldMatrix[getEyeIndex()];
}

/** @public-api */
highp mat4 getClipFromWorldMatrix(int eyeIndex) {
    return frameUniforms.clipFromWorldMatrix[eyeIndex];
}

/** @public-api */
highp mat4 getWorldFromClipMatrix() {
    return frameUniforms.worldFromClipMatrix;
}

#if defined(VARIANT_HAS_MOT)
// Previous render's unjittered clip-from-world matrix, in this frame's world space.
// Mono only: motion vectors are disabled with stereo.
highp mat4 getPrevClipFromWorldMatrix() {
    return frameUniforms.prevClipFromWorldMatrix;
}
#endif

#if CLIENT_MATERIAL_API_LEVEL >= UNSTABLE_MATERIAL_API_LEVEL
/**
 * Transforms a 2D clip-space position (x, y) directly into an un-normalized, un-translated world-space ray direction.
 * This implicitly uses a z-coordinate of 1.0 (meaning x, y on the near plane in inverted-z convention)
 * to correctly reconstruct the un-translated world-space ray direction.
 * Invariant to camera translation and origin-shifting modes.
 * @api-level 2
 * @public-api
 */
highp vec3 getWorldRayFromClip(highp vec2 clipXY) {
    return frameUniforms.worldRayFromClipMatrix * vec3(clipXY, 1.0);
}
#else
#define getWorldRayFromClip ERROR_getWorldRayFromClip_api_level_2_END
#endif

/** @public-api */
highp mat4 getUserWorldFromWorldMatrix() {
    return frameUniforms.userWorldFromWorldMatrix;
}

/** @public-api */
float getTime() {
    return frameUniforms.time;
}

/** @public-api */
highp vec4 getUserTime() {
    return frameUniforms.userTime;
}

/** @public-api **/
highp float getUserTimeMod(float m) {
    return mod(mod(frameUniforms.userTime.x, m) + mod(frameUniforms.userTime.y, m), m);
}

/**
 * Transforms a texture UV to make it suitable for a render target attachment.
 *
 * In Vulkan, WebGPU and Metal, texture coords are Y-down but in OpenGL they are Y-up. This wrapper
 * function accounts for these differences. When sampling from non-render targets (i.e. uploaded
 * textures) these differences do not matter because OpenGL has a second piece of backwardness,
 * which is that the first row of texels in glTexImage2D is interpreted as the bottom row.
 *
 * To protect users from these differences, we recommend that materials in the SURFACE domain
 * leverage this wrapper function when sampling from offscreen render targets.
 *
 * @public-api
 */
highp vec2 uvToRenderTargetUV(const highp vec2 uv) {
#if defined(FILAMENT_MAT_UIR)
    return FILAMENT_UIR_FLIP_RT_Y ? vec2(uv.x, 1.0 - uv.y) : uv;
#else
#if defined(TARGET_METAL_ENVIRONMENT) || defined(TARGET_VULKAN_ENVIRONMENT) || defined(TARGET_WEBGPU_ENVIRONMENT)
    return vec2(uv.x, 1.0 - uv.y);
#else
    return uv;
#endif
#endif
}

// TODO: below shouldn't be accessible from post-process materials

/** @public-api */
highp vec4 getResolution() {
    return frameUniforms.resolution;
}

/** @public-api */
highp vec3 getWorldCameraPosition() {
    return frameUniforms.worldFromViewMatrix[3].xyz;
}

/** @public-api, @deprecated use getUserWorldPosition() or getUserWorldFromWorldMatrix() instead  */
highp vec3 getWorldOffset() {
    return getUserWorldFromWorldMatrix()[3].xyz;
}

/** @public-api */
float getExposure() {
    // NOTE: this is a highp uniform only to work around #3602 (qualcomm)
    // We are intentionally casting it to mediump here, as per the Materials doc.
    return frameUniforms.exposure;
}

/** @public-api */
float getEV100() {
    return frameUniforms.ev100;
}

//------------------------------------------------------------------------------
// user defined globals
//------------------------------------------------------------------------------

highp vec4 getMaterialGlobal0() {
    return frameUniforms.custom[0];
}

highp vec4 getMaterialGlobal1() {
    return frameUniforms.custom[1];
}

highp vec4 getMaterialGlobal2() {
    return frameUniforms.custom[2];
}

highp vec4 getMaterialGlobal3() {
    return frameUniforms.custom[3];
}
