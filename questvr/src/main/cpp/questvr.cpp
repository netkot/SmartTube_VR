// SmartTube for Meta Quest: immersive video player (OpenXR + OpenGL ES 3).
//
// The app's ExoPlayer renders into a SurfaceTexture backed by an external OES texture owned by this render thread.
// Each eye draws a mesh textured with the video:
//  - spherical video: ExoPlayer's projection meshes (equirect / EAC mesh / VR180), centered on the eyes;
//  - flat video: a virtual screen fixed in the room.
// Stereo layouts use the same texture matrices as ExoPlayer's ProjectionRenderer.

#include <jni.h>
#include <android/log.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define LOG_TAG "QuestVR"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define XR_CHECK(call)                                                              \
    do {                                                                            \
        XrResult _r = (call);                                                       \
        if (XR_FAILED(_r)) {                                                        \
            LOGE("%s failed: %d (%s:%d)", #call, (int) _r, __FILE__, __LINE__);     \
            return false;                                                           \
        }                                                                           \
    } while (0)

namespace {

// Keep in sync with VrPlayerActivity
constexpr int INPUT_PLAY_PAUSE = 1;
constexpr int INPUT_SEEK_FORWARD = 2;
constexpr int INPUT_SEEK_BACK = 3;
constexpr int INPUT_NEXT_MODE = 4;

// ExoPlayer C.STEREO_MODE_*
constexpr int STEREO_MODE_MONO = 0;
constexpr int STEREO_MODE_TOP_BOTTOM = 1;
constexpr int STEREO_MODE_LEFT_RIGHT = 2;

// ExoPlayer Projection.DRAW_MODE_*
constexpr int DRAW_MODE_TRIANGLES = 0;
constexpr int DRAW_MODE_TRIANGLES_STRIP = 1;
constexpr int DRAW_MODE_TRIANGLES_FAN = 2;

// Virtual screen for flat video
constexpr float SCREEN_DISTANCE = 3.0f;
constexpr float SCREEN_MAX_WIDTH = 4.2f;
constexpr float SCREEN_MAX_HEIGHT = 2.6f;

// Loading spinner: head-locked, straight ahead
constexpr float SPINNER_DISTANCE = 2.0f;
constexpr float SPINNER_SIZE = 0.22f; // full width, meters

// ---------------------------------------------------------------------------------------------
// Math (column-major 4x4)
// ---------------------------------------------------------------------------------------------

struct Mat4 {
    float m[16];
};

Mat4 projectionFromFov(const XrFovf &fov, float nearZ, float farZ) {
    const float tanLeft = tanf(fov.angleLeft);
    const float tanRight = tanf(fov.angleRight);
    const float tanDown = tanf(fov.angleDown);
    const float tanUp = tanf(fov.angleUp);
    const float w = tanRight - tanLeft;
    const float h = tanUp - tanDown;

    Mat4 r{};
    r.m[0] = 2.0f / w;
    r.m[5] = 2.0f / h;
    r.m[8] = (tanRight + tanLeft) / w;
    r.m[9] = (tanUp + tanDown) / h;
    r.m[10] = -(farZ + nearZ) / (farZ - nearZ);
    r.m[11] = -1.0f;
    r.m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
    return r;
}

// Inverse of the eye pose. withTranslation = false keeps the content centered on the eyes (spherical video).
Mat4 viewFromPose(const XrPosef &pose, bool withTranslation) {
    const XrQuaternionf &q = pose.orientation;
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    // Rotation matrix R (column-major), then transpose it (inverse of a pure rotation).
    const float r00 = 1 - 2 * (y * y + z * z), r10 = 2 * (x * y + w * z), r20 = 2 * (x * z - w * y);
    const float r01 = 2 * (x * y - w * z), r11 = 1 - 2 * (x * x + z * z), r21 = 2 * (y * z + w * x);
    const float r02 = 2 * (x * z + w * y), r12 = 2 * (y * z - w * x), r22 = 1 - 2 * (x * x + y * y);

    Mat4 v{};
    v.m[0] = r00; v.m[4] = r10; v.m[8] = r20;
    v.m[1] = r01; v.m[5] = r11; v.m[9] = r21;
    v.m[2] = r02; v.m[6] = r12; v.m[10] = r22;
    v.m[15] = 1.0f;

    if (withTranslation) {
        const XrVector3f &p = pose.position;
        v.m[12] = -(v.m[0] * p.x + v.m[4] * p.y + v.m[8] * p.z);
        v.m[13] = -(v.m[1] * p.x + v.m[5] * p.y + v.m[9] * p.z);
        v.m[14] = -(v.m[2] * p.x + v.m[6] * p.y + v.m[10] * p.z);
    }
    return v;
}

Mat4 multiply(const Mat4 &a, const Mat4 &b) {
    Mat4 r{};
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float s = 0;
            for (int k = 0; k < 4; k++) {
                s += a.m[k * 4 + row] * b.m[col * 4 + k];
            }
            r.m[col * 4 + row] = s;
        }
    }
    return r;
}

// ExoPlayer ProjectionRenderer texture matrices (3x3, column-major). Mesh v = 0 is the bottom of the frame.
const float TEX_MATRIX_WHOLE[9] = {1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f, 1.0f};
const float TEX_MATRIX_TOP[9] = {1.0f, 0.0f, 0.0f, 0.0f, -0.5f, 0.0f, 0.0f, 0.5f, 1.0f};
const float TEX_MATRIX_BOTTOM[9] = {1.0f, 0.0f, 0.0f, 0.0f, -0.5f, 0.0f, 0.0f, 1.0f, 1.0f};
const float TEX_MATRIX_LEFT[9] = {0.5f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f, 1.0f};
const float TEX_MATRIX_RIGHT[9] = {0.5f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.5f, 1.0f, 1.0f};

const float *texMatrixFor(int stereoMode, bool rightEye) {
    if (stereoMode == STEREO_MODE_TOP_BOTTOM) {
        return rightEye ? TEX_MATRIX_BOTTOM : TEX_MATRIX_TOP;
    }
    if (stereoMode == STEREO_MODE_LEFT_RIGHT) {
        return rightEye ? TEX_MATRIX_RIGHT : TEX_MATRIX_LEFT;
    }
    return TEX_MATRIX_WHOLE; // mono, or STEREO_MODE_STEREO_MESH (each eye has its own texture coords)
}

GLenum glDrawMode(int mode) {
    switch (mode) {
        case DRAW_MODE_TRIANGLES_STRIP: return GL_TRIANGLE_STRIP;
        case DRAW_MODE_TRIANGLES_FAN: return GL_TRIANGLE_FAN;
        case DRAW_MODE_TRIANGLES:
        default: return GL_TRIANGLES;
    }
}

// ---------------------------------------------------------------------------------------------
// GL helpers
// ---------------------------------------------------------------------------------------------

GLuint compileShader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        LOGE("Shader compile error: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint linkProgram(const char *vs, const char *fs) {
    GLuint v = compileShader(GL_VERTEX_SHADER, vs);
    GLuint f = compileShader(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) {
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        LOGE("Program link error: %s", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

const char *kVideoVs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
uniform mat4 uMvp;
uniform mat3 uTexMatrix;
out vec2 vUv;
void main() {
    vUv = (uTexMatrix * vec3(aUv, 1.0)).xy;
    gl_Position = uMvp * vec4(aPos, 1.0);
}
)";

// Video frames are sRGB-encoded; the swapchain is sRGB, so decode to linear here and let the hardware encode back.
const char *kVideoFs = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
uniform samplerExternalOES uTexture;
in vec2 vUv;
out vec4 outColor;
void main() {
    vec3 c = texture(uTexture, vUv).rgb;
    vec3 lin = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c));
    outColor = vec4(lin, 1.0);
}
)";

// Loading spinner: a ring with a rotating fading arc (output is linear, the swapchain is sRGB).
const char *kSpinnerVs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
uniform mat4 uMvp;
out vec2 vUv;
void main() {
    vUv = aUv;
    gl_Position = uMvp * vec4(aPos, 1.0);
}
)";

const char *kSpinnerFs = R"(#version 300 es
precision mediump float;
uniform float uTime;
in vec2 vUv;
out vec4 outColor;
void main() {
    vec2 p = vUv * 2.0 - 1.0;
    float r = length(p);
    float aa = fwidth(r) * 1.5;
    float ring = smoothstep(0.68 - aa, 0.68, r) * (1.0 - smoothstep(0.88, 0.88 + aa, r));
    float a = atan(p.y, p.x) / 6.2831853 + 0.5;    // 0..1 around the ring
    float t = fract(a + uTime * 1.1);                 // rotates clockwise
    float arc = smoothstep(0.0, 0.7, t) * step(t, 0.97);
    float alpha = ring * max(arc, 0.12);
    outColor = vec4(vec3(0.85), alpha);
}
)";

// ---------------------------------------------------------------------------------------------
// Meshes
// ---------------------------------------------------------------------------------------------

struct MeshData {
    std::vector<float> vertices;  // xyz
    std::vector<float> texCoords; // uv
    int drawMode = DRAW_MODE_TRIANGLES;
};

struct GpuMesh {
    GLuint vao = 0, posVbo = 0, uvVbo = 0;
    GLsizei count = 0;
    GLenum mode = GL_TRIANGLES;
};

void destroyGpuMesh(GpuMesh &mesh) {
    if (mesh.posVbo) glDeleteBuffers(1, &mesh.posVbo);
    if (mesh.uvVbo) glDeleteBuffers(1, &mesh.uvVbo);
    if (mesh.vao) glDeleteVertexArrays(1, &mesh.vao);
    mesh = GpuMesh();
}

void uploadMesh(GpuMesh &mesh, const MeshData &data) {
    destroyGpuMesh(mesh);
    glGenVertexArrays(1, &mesh.vao);
    glBindVertexArray(mesh.vao);
    glGenBuffers(1, &mesh.posVbo);
    glBindBuffer(GL_ARRAY_BUFFER, mesh.posVbo);
    glBufferData(GL_ARRAY_BUFFER, data.vertices.size() * sizeof(float), data.vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glGenBuffers(1, &mesh.uvVbo);
    glBindBuffer(GL_ARRAY_BUFFER, mesh.uvVbo);
    glBufferData(GL_ARRAY_BUFFER, data.texCoords.size() * sizeof(float), data.texCoords.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glBindVertexArray(0);
    mesh.count = (GLsizei) (data.vertices.size() / 3);
    mesh.mode = glDrawMode(data.drawMode);
}

// Spinner quad in its own space (z = 0, facing +z), placed in front of the head every frame.
MeshData buildSpinnerQuad() {
    const float s = SPINNER_SIZE / 2;
    MeshData mesh;
    mesh.vertices = {-s, s, 0, -s, -s, 0, s, s, 0, s, -s, 0};
    mesh.texCoords = {0, 1, 0, 0, 1, 1, 1, 0};
    mesh.drawMode = DRAW_MODE_TRIANGLES_STRIP;
    return mesh;
}

// Model matrix of a pose (rotation + translation), column-major.
Mat4 modelFromPose(const XrQuaternionf &q, const XrVector3f &p) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    Mat4 m{};
    m.m[0] = 1 - 2 * (y * y + z * z); m.m[1] = 2 * (x * y + w * z); m.m[2] = 2 * (x * z - w * y);
    m.m[4] = 2 * (x * y - w * z); m.m[5] = 1 - 2 * (x * x + z * z); m.m[6] = 2 * (y * z + w * x);
    m.m[8] = 2 * (x * z + w * y); m.m[9] = 2 * (y * z - w * x); m.m[10] = 1 - 2 * (x * x + y * y);
    m.m[12] = p.x; m.m[13] = p.y; m.m[14] = p.z; m.m[15] = 1;
    return m;
}

// Flat virtual screen in front of the user. aspect = width / height of one eye's picture.
MeshData buildScreen(float aspect) {
    float w = SCREEN_MAX_WIDTH;
    float h = w / aspect;
    if (h > SCREEN_MAX_HEIGHT) {
        h = SCREEN_MAX_HEIGHT;
        w = h * aspect;
    }
    const float x = w / 2, y = h / 2, z = -SCREEN_DISTANCE;
    MeshData mesh;
    // Triangle strip: top-left, bottom-left, top-right, bottom-right. v = 0 is the bottom of the frame (ExoPlayer meshes).
    mesh.vertices = {-x, y, z, -x, -y, z, x, y, z, x, -y, z};
    mesh.texCoords = {0, 1, 0, 0, 1, 1, 1, 0};
    mesh.drawMode = DRAW_MODE_TRIANGLES_STRIP;
    return mesh;
}

// ---------------------------------------------------------------------------------------------
// App
// ---------------------------------------------------------------------------------------------

struct Swapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
};

struct SceneConfig {
    MeshData left;
    MeshData right;
    int stereoMode = STEREO_MODE_MONO;
    bool flat = true;
};

struct App {
    JavaVM *vm = nullptr;
    JNIEnv *env = nullptr; // render thread
    jobject activity = nullptr; // global ref
    jmethodID onVideoTextureCreated = nullptr;
    jmethodID updateVideoTexture = nullptr;
    jmethodID releaseVideoTexture = nullptr;
    jmethodID onVrInput = nullptr;
    jmethodID onNativeExit = nullptr;

    std::thread thread;
    std::atomic<bool> destroyRequested{false};
    std::atomic<bool> resumed{false};
    bool exitNotified = false;

    // Scene config from the Java side
    std::mutex sceneMutex;
    bool scenePending = false;
    SceneConfig pendingScene;

    // OpenXR
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace appSpace = XR_NULL_HANDLE;
    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning = false;
    bool exitRequested = false;
    std::vector<XrViewConfigurationView> configViews;
    std::vector<XrView> views;
    std::vector<Swapchain> swapchains;

    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction exitAction = XR_NULL_HANDLE;
    XrAction playPauseAction = XR_NULL_HANDLE;
    XrAction modeAction = XR_NULL_HANDLE;
    XrAction seekAction = XR_NULL_HANDLE;
    bool seekArmed = true;

    // EGL / GL
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface pbuffer = EGL_NO_SURFACE;
    GLuint fbo = 0;
    GLuint videoProgram = 0;
    GLint videoMvpLoc = -1, videoTexMatrixLoc = -1, videoSamplerLoc = -1;
    GLuint spinnerProgram = 0;
    GLint spinnerMvpLoc = -1, spinnerTimeLoc = -1;
    GLuint videoTexture = 0;
    bool hasVideoFrame = false;
    std::atomic<bool> buffering{true}; // from the player (Java side)
    Mat4 spinnerModel{};               // head-locked, updated every frame
    std::chrono::steady_clock::time_point startTime = std::chrono::steady_clock::now();

    GpuMesh spinnerMesh;
    GpuMesh leftMesh;
    GpuMesh rightMesh;
    int stereoMode = STEREO_MODE_MONO;
    bool flat = true;
    bool sceneReady = false;
};

void callJavaVoid(App &app, jmethodID method) {
    if (!method) return;
    app.env->CallVoidMethod(app.activity, method);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
    }
}

void sendInput(App &app, int event) {
    if (!app.onVrInput) return;
    app.env->CallVoidMethod(app.activity, app.onVrInput, (jint) event);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
    }
}

bool initJni(App &app) {
    jclass cls = app.env->GetObjectClass(app.activity);
    app.onVideoTextureCreated = app.env->GetMethodID(cls, "onVideoTextureCreated", "(I)V");
    app.updateVideoTexture = app.env->GetMethodID(cls, "updateVideoTexture", "()Z");
    app.releaseVideoTexture = app.env->GetMethodID(cls, "releaseVideoTexture", "()V");
    app.onVrInput = app.env->GetMethodID(cls, "onVrInput", "(I)V");
    app.onNativeExit = app.env->GetMethodID(cls, "onNativeExit", "()V");
    app.env->DeleteLocalRef(cls);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
        return false;
    }
    return app.onVideoTextureCreated && app.updateVideoTexture && app.releaseVideoTexture && app.onVrInput &&
           app.onNativeExit;
}

// --- EGL ---

bool initEgl(App &app) {
    app.display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (app.display == EGL_NO_DISPLAY || !eglInitialize(app.display, nullptr, nullptr)) {
        LOGE("eglInitialize failed");
        return false;
    }

    const EGLint configAttribs[] = {
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
            EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
            EGL_NONE
    };
    EGLint numConfigs = 0;
    if (!eglChooseConfig(app.display, configAttribs, &app.config, 1, &numConfigs) || numConfigs < 1) {
        LOGE("eglChooseConfig failed");
        return false;
    }

    const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    app.context = eglCreateContext(app.display, app.config, EGL_NO_CONTEXT, contextAttribs);
    if (app.context == EGL_NO_CONTEXT) {
        LOGE("eglCreateContext failed");
        return false;
    }

    const EGLint pbufferAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    app.pbuffer = eglCreatePbufferSurface(app.display, app.config, pbufferAttribs);
    if (app.pbuffer == EGL_NO_SURFACE || !eglMakeCurrent(app.display, app.pbuffer, app.pbuffer, app.context)) {
        LOGE("eglMakeCurrent failed");
        return false;
    }

    LOGI("GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    return true;
}

void destroyEgl(App &app) {
    if (app.display != EGL_NO_DISPLAY) {
        eglMakeCurrent(app.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (app.pbuffer != EGL_NO_SURFACE) eglDestroySurface(app.display, app.pbuffer);
        if (app.context != EGL_NO_CONTEXT) eglDestroyContext(app.display, app.context);
        eglTerminate(app.display);
    }
    app.display = EGL_NO_DISPLAY;
    app.context = EGL_NO_CONTEXT;
    app.pbuffer = EGL_NO_SURFACE;
}

// --- Scene ---

bool initScene(App &app) {
    app.videoProgram = linkProgram(kVideoVs, kVideoFs);
    app.spinnerProgram = linkProgram(kSpinnerVs, kSpinnerFs);
    if (!app.videoProgram || !app.spinnerProgram) {
        return false;
    }
    app.videoMvpLoc = glGetUniformLocation(app.videoProgram, "uMvp");
    app.videoTexMatrixLoc = glGetUniformLocation(app.videoProgram, "uTexMatrix");
    app.videoSamplerLoc = glGetUniformLocation(app.videoProgram, "uTexture");
    app.spinnerMvpLoc = glGetUniformLocation(app.spinnerProgram, "uMvp");
    app.spinnerTimeLoc = glGetUniformLocation(app.spinnerProgram, "uTime");

    uploadMesh(app.spinnerMesh, buildSpinnerQuad());

    glGenTextures(1, &app.videoTexture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, app.videoTexture);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    glGenFramebuffers(1, &app.fbo);

    // Hand the texture to Java: SurfaceTexture + Surface for the player (GL context is current on this thread)
    app.env->CallVoidMethod(app.activity, app.onVideoTextureCreated, (jint) app.videoTexture);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
        return false;
    }
    return true;
}

void destroyScene(App &app) {
    // Java side releases SurfaceTexture/Surface while our GL context is still current
    callJavaVoid(app, app.releaseVideoTexture);
    destroyGpuMesh(app.spinnerMesh);
    destroyGpuMesh(app.leftMesh);
    destroyGpuMesh(app.rightMesh);
    if (app.videoTexture) glDeleteTextures(1, &app.videoTexture);
    if (app.fbo) glDeleteFramebuffers(1, &app.fbo);
    if (app.videoProgram) glDeleteProgram(app.videoProgram);
    if (app.spinnerProgram) glDeleteProgram(app.spinnerProgram);
    app.videoTexture = app.fbo = app.videoProgram = app.spinnerProgram = 0;
}

void applyPendingScene(App &app) {
    SceneConfig scene;
    {
        std::lock_guard<std::mutex> lock(app.sceneMutex);
        if (!app.scenePending) {
            return;
        }
        scene = std::move(app.pendingScene);
        app.pendingScene = SceneConfig();
        app.scenePending = false;
    }
    uploadMesh(app.leftMesh, scene.left);
    uploadMesh(app.rightMesh, scene.right);
    app.stereoMode = scene.stereoMode;
    app.flat = scene.flat;
    app.sceneReady = true;
    LOGI("Scene: %s, stereoMode=%d, vertices L/R=%d/%d", scene.flat ? "flat" : "sphere", scene.stereoMode,
         (int) app.leftMesh.count, (int) app.rightMesh.count);
}

void drawMesh(const GpuMesh &mesh) {
    glBindVertexArray(mesh.vao);
    glDrawArrays(mesh.mode, 0, mesh.count);
    glBindVertexArray(0);
}

void renderEye(App &app, GLuint colorTexture, int width, int height, const XrView &view, bool rightEye) {
    glBindFramebuffer(GL_FRAMEBUFFER, app.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTexture, 0);
    glViewport(0, 0, width, height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);

    const Mat4 proj = projectionFromFov(view.fov, 0.1f, 200.0f);
    const bool showVideo = app.hasVideoFrame && app.sceneReady;

    // Until the first frame: just black (plus the spinner below)
    if (showVideo) {
        // Flat screen is fixed in the room; spherical video stays centered on the eyes.
        const Mat4 mvp = multiply(proj, viewFromPose(view.pose, app.flat));
        glUseProgram(app.videoProgram);
        glUniformMatrix4fv(app.videoMvpLoc, 1, GL_FALSE, mvp.m);
        glUniformMatrix3fv(app.videoTexMatrixLoc, 1, GL_FALSE, texMatrixFor(app.stereoMode, rightEye));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, app.videoTexture);
        glUniform1i(app.videoSamplerLoc, 0);
        drawMesh(rightEye ? app.rightMesh : app.leftMesh);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    }

    if (!showVideo || app.buffering) {
        const float time = std::chrono::duration<float>(std::chrono::steady_clock::now() - app.startTime).count();
        const Mat4 mvp = multiply(proj, multiply(viewFromPose(view.pose, true), app.spinnerModel));
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(app.spinnerProgram);
        glUniformMatrix4fv(app.spinnerMvpLoc, 1, GL_FALSE, mvp.m);
        glUniform1f(app.spinnerTimeLoc, time);
        drawMesh(app.spinnerMesh);
        glDisable(GL_BLEND);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// --- OpenXR ---

bool initLoader(App &app) {
    PFN_xrInitializeLoaderKHR initializeLoader = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                                   (PFN_xrVoidFunction *) &initializeLoader));
    XrLoaderInitInfoAndroidKHR loaderInfo{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    loaderInfo.applicationVM = app.vm;
    loaderInfo.applicationContext = app.activity;
    XR_CHECK(initializeLoader((const XrLoaderInitInfoBaseHeaderKHR *) &loaderInfo));
    return true;
}

bool createInstance(App &app) {
    const char *extensions[] = {
            XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
            XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
    };

    XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    androidInfo.applicationVM = app.vm;
    androidInfo.applicationActivity = app.activity;

    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    createInfo.next = &androidInfo;
    createInfo.enabledExtensionCount = sizeof(extensions) / sizeof(extensions[0]);
    createInfo.enabledExtensionNames = extensions;
    strncpy(createInfo.applicationInfo.applicationName, "SmartTube VR", XR_MAX_APPLICATION_NAME_SIZE - 1);
    createInfo.applicationInfo.applicationVersion = 1;
    strncpy(createInfo.applicationInfo.engineName, "SmartTube", XR_MAX_ENGINE_NAME_SIZE - 1);
    createInfo.applicationInfo.engineVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;

    XR_CHECK(xrCreateInstance(&createInfo, &app.instance));

    XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(app.instance, &props))) {
        LOGI("OpenXR runtime: %s %d.%d.%d", props.runtimeName,
             (int) XR_VERSION_MAJOR(props.runtimeVersion), (int) XR_VERSION_MINOR(props.runtimeVersion),
             (int) XR_VERSION_PATCH(props.runtimeVersion));
    }

    XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
    systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(app.instance, &systemInfo, &app.systemId));

    PFN_xrGetOpenGLESGraphicsRequirementsKHR getRequirements = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(app.instance, "xrGetOpenGLESGraphicsRequirementsKHR",
                                   (PFN_xrVoidFunction *) &getRequirements));
    XrGraphicsRequirementsOpenGLESKHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    XR_CHECK(getRequirements(app.instance, app.systemId, &requirements));
    return true;
}

bool createAction(App &app, const char *name, const char *localizedName, XrActionType type, XrAction *action) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    info.actionType = type;
    strncpy(info.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    strncpy(info.localizedActionName, localizedName, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    XR_CHECK(xrCreateAction(app.actionSet, &info, action));
    return true;
}

bool createActions(App &app) {
    XrActionSetCreateInfo setInfo{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(setInfo.actionSetName, "player");
    strcpy(setInfo.localizedActionSetName, "Player");
    XR_CHECK(xrCreateActionSet(app.instance, &setInfo, &app.actionSet));

    if (!createAction(app, "exit", "Exit", XR_ACTION_TYPE_BOOLEAN_INPUT, &app.exitAction) ||
        !createAction(app, "play_pause", "Play/Pause", XR_ACTION_TYPE_BOOLEAN_INPUT, &app.playPauseAction) ||
        !createAction(app, "mode", "Projection mode", XR_ACTION_TYPE_BOOLEAN_INPUT, &app.modeAction) ||
        !createAction(app, "seek", "Seek", XR_ACTION_TYPE_FLOAT_INPUT, &app.seekAction)) {
        return false;
    }

    struct Binding {
        XrAction action;
        const char *path;
    };
    const Binding bindings[] = {
            {app.exitAction, "/user/hand/right/input/b/click"},
            {app.exitAction, "/user/hand/left/input/y/click"},
            {app.playPauseAction, "/user/hand/right/input/trigger/value"},
            {app.playPauseAction, "/user/hand/left/input/trigger/value"},
            {app.modeAction, "/user/hand/right/input/a/click"},
            {app.modeAction, "/user/hand/left/input/x/click"},
            {app.seekAction, "/user/hand/right/input/thumbstick/x"},
            {app.seekAction, "/user/hand/left/input/thumbstick/x"},
    };

    std::vector<XrActionSuggestedBinding> suggested;
    for (const Binding &b : bindings) {
        XrPath path;
        XR_CHECK(xrStringToPath(app.instance, b.path, &path));
        suggested.push_back({b.action, path});
    }

    XrPath profile;
    XR_CHECK(xrStringToPath(app.instance, "/interaction_profiles/oculus/touch_controller", &profile));
    XrInteractionProfileSuggestedBinding suggestedBindings{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggestedBindings.interactionProfile = profile;
    suggestedBindings.suggestedBindings = suggested.data();
    suggestedBindings.countSuggestedBindings = (uint32_t) suggested.size();
    XR_CHECK(xrSuggestInteractionProfileBindings(app.instance, &suggestedBindings));
    return true;
}

bool createSession(App &app) {
    XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    binding.display = app.display;
    binding.config = app.config;
    binding.context = app.context;

    XrSessionCreateInfo info{XR_TYPE_SESSION_CREATE_INFO};
    info.next = &binding;
    info.systemId = app.systemId;
    XR_CHECK(xrCreateSession(app.instance, &info, &app.session));

    XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace.orientation.w = 1.0f;
    XR_CHECK(xrCreateReferenceSpace(app.session, &spaceInfo, &app.appSpace));

    XrSessionActionSetsAttachInfo attachInfo{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attachInfo.countActionSets = 1;
    attachInfo.actionSets = &app.actionSet;
    XR_CHECK(xrAttachSessionActionSets(app.session, &attachInfo));
    return true;
}

bool createSwapchains(App &app) {
    uint32_t viewCount = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(app.instance, app.systemId,
                                               XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr));
    app.configViews.resize(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    XR_CHECK(xrEnumerateViewConfigurationViews(app.instance, app.systemId,
                                               XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount, &viewCount,
                                               app.configViews.data()));
    app.views.resize(viewCount, {XR_TYPE_VIEW});

    uint32_t formatCount = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(app.session, 0, &formatCount, nullptr));
    std::vector<int64_t> formats(formatCount);
    XR_CHECK(xrEnumerateSwapchainFormats(app.session, formatCount, &formatCount, formats.data()));

    // sRGB swapchain: shaders output linear color, the hardware encodes it.
    int64_t format = formats.empty() ? GL_RGBA8 : formats[0];
    for (int64_t f : formats) {
        if (f == GL_SRGB8_ALPHA8) {
            format = f;
            break;
        }
    }
    LOGI("Swapchain format: 0x%llx, views: %u, size: %ux%u", (long long) format, viewCount,
         app.configViews[0].recommendedImageRectWidth, app.configViews[0].recommendedImageRectHeight);

    app.swapchains.resize(viewCount);
    for (uint32_t i = 0; i < viewCount; i++) {
        Swapchain &sc = app.swapchains[i];
        sc.width = (int32_t) app.configViews[i].recommendedImageRectWidth;
        sc.height = (int32_t) app.configViews[i].recommendedImageRectHeight;

        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        info.format = format;
        info.sampleCount = 1;
        info.width = sc.width;
        info.height = sc.height;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        XR_CHECK(xrCreateSwapchain(app.session, &info, &sc.handle));

        uint32_t imageCount = 0;
        XR_CHECK(xrEnumerateSwapchainImages(sc.handle, 0, &imageCount, nullptr));
        sc.images.resize(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
        XR_CHECK(xrEnumerateSwapchainImages(sc.handle, imageCount, &imageCount,
                                            (XrSwapchainImageBaseHeader *) sc.images.data()));
    }
    return true;
}

void destroyXr(App &app) {
    for (Swapchain &sc : app.swapchains) {
        if (sc.handle != XR_NULL_HANDLE) xrDestroySwapchain(sc.handle);
    }
    app.swapchains.clear();
    if (app.appSpace != XR_NULL_HANDLE) xrDestroySpace(app.appSpace);
    if (app.session != XR_NULL_HANDLE) xrDestroySession(app.session);
    if (app.actionSet != XR_NULL_HANDLE) xrDestroyActionSet(app.actionSet);
    if (app.instance != XR_NULL_HANDLE) xrDestroyInstance(app.instance);
    app.appSpace = XR_NULL_HANDLE;
    app.session = XR_NULL_HANDLE;
    app.actionSet = XR_NULL_HANDLE;
    app.instance = XR_NULL_HANDLE;
}

void requestExit(App &app) {
    if (app.exitRequested) {
        return;
    }
    app.exitRequested = true;
    if (app.session != XR_NULL_HANDLE && app.sessionRunning) {
        xrRequestExitSession(app.session);
    }
}

// Returns false when the loop should end.
bool pollEvents(App &app) {
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(app.instance, &event) == XR_SUCCESS) {
        switch (event.type) {
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                LOGW("Instance loss pending");
                return false;
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                const auto &e = *reinterpret_cast<XrEventDataSessionStateChanged *>(&event);
                app.sessionState = e.state;
                LOGI("Session state: %d", (int) e.state);
                switch (e.state) {
                    case XR_SESSION_STATE_READY: {
                        XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
                        beginInfo.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                        if (XR_SUCCEEDED(xrBeginSession(app.session, &beginInfo))) {
                            app.sessionRunning = true;
                        } else {
                            LOGE("xrBeginSession failed");
                            return false;
                        }
                        break;
                    }
                    case XR_SESSION_STATE_STOPPING:
                        xrEndSession(app.session);
                        app.sessionRunning = false;
                        break;
                    case XR_SESSION_STATE_EXITING:
                    case XR_SESSION_STATE_LOSS_PENDING:
                        return false;
                    default:
                        break;
                }
                break;
            }
            default:
                break;
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    return true;
}

bool pressed(App &app, XrAction action) {
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = action;
    XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(app.session, &getInfo, &state)) &&
           state.isActive && state.changedSinceLastSync && state.currentState;
}

void handleInput(App &app) {
    if (app.sessionState != XR_SESSION_STATE_FOCUSED) {
        return;
    }

    XrActiveActionSet active{app.actionSet, XR_NULL_PATH};
    XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &active;
    if (XR_FAILED(xrSyncActions(app.session, &syncInfo))) {
        return;
    }

    if (pressed(app, app.exitAction)) {
        LOGI("Exit pressed");
        requestExit(app);
        return;
    }
    if (pressed(app, app.playPauseAction)) {
        sendInput(app, INPUT_PLAY_PAUSE);
    }
    if (pressed(app, app.modeAction)) {
        sendInput(app, INPUT_NEXT_MODE);
    }

    // Thumbstick: one seek step per flick (re-armed when the stick returns to the center)
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = app.seekAction;
    XrActionStateFloat seek{XR_TYPE_ACTION_STATE_FLOAT};
    if (XR_SUCCEEDED(xrGetActionStateFloat(app.session, &getInfo, &seek)) && seek.isActive) {
        if (app.seekArmed && fabsf(seek.currentState) > 0.7f) {
            app.seekArmed = false;
            sendInput(app, seek.currentState > 0 ? INPUT_SEEK_FORWARD : INPUT_SEEK_BACK);
        } else if (fabsf(seek.currentState) < 0.3f) {
            app.seekArmed = true;
        }
    }
}

void latchVideoFrame(App &app) {
    jboolean updated = app.env->CallBooleanMethod(app.activity, app.updateVideoTexture);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
        return;
    }
    if (updated && !app.hasVideoFrame) {
        LOGI("First video frame");
        app.hasVideoFrame = true;
    }
}

void renderFrame(App &app) {
    XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(app.session, &waitInfo, &frameState))) {
        return;
    }
    XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(app.session, &beginInfo))) {
        return;
    }

    handleInput(app);
    applyPendingScene(app);
    latchVideoFrame(app);

    std::vector<XrCompositionLayerProjectionView> projectionViews;
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    std::vector<XrCompositionLayerBaseHeader *> layers;

    if (frameState.shouldRender) {
        XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
        locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locateInfo.displayTime = frameState.predictedDisplayTime;
        locateInfo.space = app.appSpace;
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        uint32_t viewCount = 0;
        XrResult r = xrLocateViews(app.session, &locateInfo, &viewState, (uint32_t) app.views.size(), &viewCount,
                                   app.views.data());
        const bool orientationValid =
                XR_SUCCEEDED(r) && (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);

        if (orientationValid) {
            // Spinner straight ahead of the head (between the eyes), facing the user
            const XrQuaternionf &q = app.views[0].pose.orientation;
            XrVector3f head{0, 0, 0};
            for (uint32_t i = 0; i < viewCount; i++) {
                head.x += app.views[i].pose.position.x / viewCount;
                head.y += app.views[i].pose.position.y / viewCount;
                head.z += app.views[i].pose.position.z / viewCount;
            }
            Mat4 rot = modelFromPose(q, {0, 0, 0});
            XrVector3f pos{head.x - rot.m[8] * SPINNER_DISTANCE, head.y - rot.m[9] * SPINNER_DISTANCE,
                           head.z - rot.m[10] * SPINNER_DISTANCE};
            app.spinnerModel = modelFromPose(q, pos);

            projectionViews.resize(viewCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
            for (uint32_t i = 0; i < viewCount; i++) {
                Swapchain &sc = app.swapchains[i];
                uint32_t imageIndex = 0;
                XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex);
                XrSwapchainImageWaitInfo imageWaitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                imageWaitInfo.timeout = XR_INFINITE_DURATION;
                xrWaitSwapchainImage(sc.handle, &imageWaitInfo);

                renderEye(app, sc.images[imageIndex].image, sc.width, sc.height, app.views[i], i == 1);

                XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(sc.handle, &releaseInfo);

                projectionViews[i].pose = app.views[i].pose;
                projectionViews[i].fov = app.views[i].fov;
                projectionViews[i].subImage.swapchain = sc.handle;
                projectionViews[i].subImage.imageRect.offset = {0, 0};
                projectionViews[i].subImage.imageRect.extent = {sc.width, sc.height};
            }
            layer.space = app.appSpace;
            layer.viewCount = (uint32_t) projectionViews.size();
            layer.views = projectionViews.data();
            layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader *>(&layer));
        }
    }

    XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = (uint32_t) layers.size();
    endInfo.layers = layers.data();
    xrEndFrame(app.session, &endInfo);
}

void renderThread(App *app) {
    app->vm->AttachCurrentThread(&app->env, nullptr);
    LOGI("Render thread started");

    bool ok = initJni(*app) && initLoader(*app) && createInstance(*app) && createActions(*app) &&
              initEgl(*app) && createSession(*app) && createSwapchains(*app) && initScene(*app);

    if (ok) {
        while (!app->destroyRequested) {
            if (!pollEvents(*app)) {
                break;
            }
            if (app->sessionRunning) {
                renderFrame(*app);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    } else {
        LOGE("Init failed");
    }

    // Session is over: ask Java to finish the activity, then wait until it has detached the player
    // from our surface (onDestroy -> nativeDestroy) before releasing anything.
    if (!app->destroyRequested && app->onNativeExit) {
        app->exitNotified = true;
        callJavaVoid(*app, app->onNativeExit);
    }
    while (!app->destroyRequested) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (app->display != EGL_NO_DISPLAY) {
        destroyScene(*app);
    }
    destroyXr(*app);
    destroyEgl(*app);

    LOGI("Render thread finished");
    app->vm->DetachCurrentThread();
}

void copyFloats(JNIEnv *env, jfloatArray array, std::vector<float> &out) {
    if (!array) {
        out.clear();
        return;
    }
    const jsize length = env->GetArrayLength(array);
    out.resize(length);
    env->GetFloatArrayRegion(array, 0, length, out.data());
}

void postScene(App *app, SceneConfig &&scene) {
    std::lock_guard<std::mutex> lock(app->sceneMutex);
    app->pendingScene = std::move(scene);
    app->scenePending = true;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// JNI
// ---------------------------------------------------------------------------------------------

extern "C" JNIEXPORT jlong JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeCreate(JNIEnv *env, jclass, jobject activity) {
    auto *app = new App();
    env->GetJavaVM(&app->vm);
    app->activity = env->NewGlobalRef(activity);
    app->thread = std::thread(renderThread, app);
    return reinterpret_cast<jlong>(app);
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeResume(JNIEnv *, jclass, jlong handle) {
    reinterpret_cast<App *>(handle)->resumed = true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativePause(JNIEnv *, jclass, jlong handle) {
    reinterpret_cast<App *>(handle)->resumed = false;
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeSetBuffering(JNIEnv *, jclass, jlong handle, jboolean buffering) {
    reinterpret_cast<App *>(handle)->buffering = buffering;
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeDestroy(JNIEnv *env, jclass, jlong handle) {
    auto *app = reinterpret_cast<App *>(handle);
    app->destroyRequested = true;
    if (app->thread.joinable()) {
        app->thread.join();
    }
    env->DeleteGlobalRef(app->activity);
    delete app;
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeSetMesh(JNIEnv *env, jclass, jlong handle, jint stereoMode,
                                                         jfloatArray leftVertices, jfloatArray leftTexCoords,
                                                         jint leftDrawMode,
                                                         jfloatArray rightVertices, jfloatArray rightTexCoords,
                                                         jint rightDrawMode) {
    SceneConfig scene;
    copyFloats(env, leftVertices, scene.left.vertices);
    copyFloats(env, leftTexCoords, scene.left.texCoords);
    scene.left.drawMode = leftDrawMode;
    copyFloats(env, rightVertices, scene.right.vertices);
    copyFloats(env, rightTexCoords, scene.right.texCoords);
    scene.right.drawMode = rightDrawMode;
    scene.stereoMode = stereoMode;
    scene.flat = false;
    postScene(reinterpret_cast<App *>(handle), std::move(scene));
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeSetFlat(JNIEnv *, jclass, jlong handle, jint stereoMode,
                                                         jfloat aspect) {
    SceneConfig scene;
    scene.left = buildScreen(aspect > 0.1f ? aspect : 16.0f / 9.0f);
    scene.right = scene.left;
    scene.stereoMode = stereoMode;
    scene.flat = true;
    postScene(reinterpret_cast<App *>(handle), std::move(scene));
}
