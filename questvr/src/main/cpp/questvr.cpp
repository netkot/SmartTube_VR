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

#include <algorithm>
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

// Control panel (drawn by VrControlPanel.java into a texture): placed in front of the user when opened
constexpr float PANEL_WIDTH = 1.6f;       // meters, keep the aspect in sync with VrControlPanel (1600x800 px)
constexpr float PANEL_HEIGHT = 0.8f;
constexpr float PANEL_DISTANCE = 1.7f;
constexpr float PANEL_DROP = 0.3f;        // panel center below the eyes
constexpr float PANEL_HIDE_SECONDS = 5.0f;
constexpr float RAY_LENGTH = 2.5f;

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

// Control panel: Android bitmap (premultiplied alpha, sRGB) -> linear premultiplied
const char *kPanelFs = R"(#version 300 es
precision mediump float;
uniform sampler2D uTexture;
in vec2 vUv;
out vec4 outColor;
void main() {
    vec4 c = texture(uTexture, vUv);
    vec3 rgb = c.a > 0.0 ? c.rgb / c.a : vec3(0.0);
    outColor = vec4(pow(rgb, vec3(2.2)) * c.a, c.a);
}
)";

// Controller ray and its dot
const char *kColorVs = R"(#version 300 es
layout(location = 0) in vec3 aPos;
uniform mat4 uMvp;
uniform float uPointSize;
void main() {
    gl_PointSize = uPointSize;
    gl_Position = uMvp * vec4(aPos, 1.0);
}
)";

const char *kColorFs = R"(#version 300 es
precision mediump float;
uniform vec4 uColor;
uniform float uRound; // 1 = round point (the ray's dot), 0 = line
out vec4 outColor;
void main() {
    float a = uColor.a;
    if (uRound > 0.5) {
        float r = length(gl_PointCoord - vec2(0.5)) * 2.0;
        a *= 1.0 - smoothstep(0.75, 1.0, r);
        if (a <= 0.0) discard;
    }
    outColor = vec4(uColor.rgb * a, a);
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

// Control panel quad around its own origin. Bitmap row 0 (top) is t = 0.
MeshData buildPanelQuad() {
    const float x = PANEL_WIDTH / 2, y = PANEL_HEIGHT / 2;
    MeshData mesh;
    mesh.vertices = {-x, y, 0, -x, -y, 0, x, y, 0, x, -y, 0};
    mesh.texCoords = {0, 0, 0, 1, 1, 0, 1, 1};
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

// Virtual screen in front of the user. aspect = width / height of one eye's picture.
// radius > 0: curved screen, a part of a cylinder around the viewer (the screen's origin is its center, +z to the viewer).
void screenSize(float aspect, float *width, float *height) {
    float w = SCREEN_MAX_WIDTH;
    float h = w / aspect;
    if (h > SCREEN_MAX_HEIGHT) {
        h = SCREEN_MAX_HEIGHT;
        w = h * aspect;
    }
    *width = w;
    *height = h;
}

MeshData buildScreen(float aspect, float radius) {
    float w, h;
    screenSize(aspect, &w, &h);
    const float x = w / 2, y = h / 2, z = 0; // placed in the room by App::screenModel
    MeshData mesh;
    if (radius > 0) {
        const int columns = 64;
        const float arc = w / radius; // the screen's width is the arc length
        for (int i = 0; i <= columns; i++) {
            const float u = (float) i / columns;
            const float a = (u - 0.5f) * arc;
            const float px = radius * sinf(a);
            const float pz = radius * (1 - cosf(a));
            mesh.vertices.insert(mesh.vertices.end(), {px, y, pz, px, -y, pz});
            mesh.texCoords.insert(mesh.texCoords.end(), {u, 1, u, 0});
        }
        mesh.drawMode = DRAW_MODE_TRIANGLES_STRIP;
        return mesh;
    }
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
    uint32_t mips = 1;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
};

struct SceneConfig {
    MeshData left;
    MeshData right;
    int stereoMode = STEREO_MODE_MONO;
    bool flat = true;
    float aspect = 16.0f / 9.0f; // flat: the mesh is built on the render thread (curved depends on the distance)
    bool curved = false;
    int videoWidth = 0;          // flat: size of the video layer
    int videoHeight = 0;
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
    jmethodID updatePanelTexture = nullptr;
    jmethodID panelHitTest = nullptr;
    jmethodID onPanelHover = nullptr;
    jmethodID onPanelClick = nullptr;
    jmethodID onPanelVisible = nullptr;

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

    // Moving the flat screen: drag with the trigger or the grip, thumbstick up/down while dragging = farther/closer.
    // A short trigger press without moving is a click.
    XrAction triggerAction = XR_NULL_HANDLE;   // float, per hand
    XrAction gripAction = XR_NULL_HANDLE;      // float, per hand
    XrAction aimAction = XR_NULL_HANDLE;       // pose, per hand
    XrAction distanceAction = XR_NULL_HANDLE;  // thumbstick y, per hand
    XrPath handPaths[2] = {XR_NULL_PATH, XR_NULL_PATH};
    XrSpace aimSpaces[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
    bool grabArmed[2] = {true, true}; // re-armed when both trigger and grip of the hand are released
    int grabHand = -1;                // hand holding the screen, -1 = none
    bool grabByTrigger = false;
    bool grabMoved = false;           // the trigger press turned into a drag (no click on release)
    XrVector3f grabOffset{};          // screen center in the controller's aim space at grab start
    XrPosef grabStartAim{};
    std::chrono::steady_clock::time_point lastInputTime = std::chrono::steady_clock::now();
    XrVector3f screenPos{0, 0, -SCREEN_DISTANCE};
    XrVector3f headPos{0, 0, 0};      // last known head position (between the eyes)
    Mat4 screenModel{};
    float screenAspect = 16.0f / 9.0f;
    bool screenCurved = false;
    float screenRadius = 0;           // curvature of the current mesh, 0 = flat
    float screenWidth = SCREEN_MAX_WIDTH, screenHeight = SCREEN_MAX_HEIGHT;

    // Flat screen as a compositor layer (quad / cylinder): the runtime samples the video straight onto the display,
    // like the system's 2D windows. Drawing it into the eye buffers resamples it twice (blurry, shimmering).
    bool cylinderSupported = false;
    bool layerSettingsSupported = false;
    uint32_t maxSwapchainWidth = 4096, maxSwapchainHeight = 4096;
    int64_t colorFormat = 0;
    int videoWidth = 0, videoHeight = 0;
    Swapchain videoSwapchain;
    bool videoLayerHasImage = false;
    GpuMesh copyMesh;                 // full-frame quad: video -> layer swapchain
    XrVector3f headForward{0, 0, -1};
    std::atomic<bool> recenterRequested{false};

    // Control panel
    GLuint panelProgram = 0;
    GLint panelMvpLoc = -1, panelSamplerLoc = -1;
    GLuint colorProgram = 0;
    GLint colorMvpLoc = -1, colorColorLoc = -1, colorPointSizeLoc = -1, colorRoundLoc = -1;
    GLuint panelTexture = 0;
    GpuMesh panelMesh;
    bool panelVisible = false;
    bool panelTextureReady = false;
    std::atomic<bool> panelPinned{false};  // paused / menu open: no auto-hide
    std::chrono::steady_clock::time_point panelActivity;
    Mat4 panelModel{};
    int rayHand = 1;                       // the hand that pressed last
    bool rayValid = false;
    XrVector3f rayStart{}, rayEnd{};
    bool rayOnPanel = false;
    float rayU = 0, rayV = 0;
    int hoverId = -1;                      // panel element under the ray, -1 = none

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
    app.updatePanelTexture = app.env->GetMethodID(cls, "updatePanelTexture", "(I)Z");
    app.panelHitTest = app.env->GetMethodID(cls, "panelHitTest", "(FF)I");
    app.onPanelHover = app.env->GetMethodID(cls, "onPanelHover", "(I)V");
    app.onPanelClick = app.env->GetMethodID(cls, "onPanelClick", "(IFF)V");
    app.onPanelVisible = app.env->GetMethodID(cls, "onPanelVisible", "(Z)V");
    app.env->DeleteLocalRef(cls);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
        return false;
    }
    return app.onVideoTextureCreated && app.updateVideoTexture && app.releaseVideoTexture && app.onVrInput &&
           app.onNativeExit && app.updatePanelTexture && app.panelHitTest && app.onPanelHover && app.onPanelClick &&
           app.onPanelVisible;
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
    app.panelProgram = linkProgram(kSpinnerVs, kPanelFs);
    app.colorProgram = linkProgram(kColorVs, kColorFs);
    if (!app.videoProgram || !app.spinnerProgram || !app.panelProgram || !app.colorProgram) {
        return false;
    }
    app.panelMvpLoc = glGetUniformLocation(app.panelProgram, "uMvp");
    app.panelSamplerLoc = glGetUniformLocation(app.panelProgram, "uTexture");
    app.colorMvpLoc = glGetUniformLocation(app.colorProgram, "uMvp");
    app.colorColorLoc = glGetUniformLocation(app.colorProgram, "uColor");
    app.colorPointSizeLoc = glGetUniformLocation(app.colorProgram, "uPointSize");
    app.colorRoundLoc = glGetUniformLocation(app.colorProgram, "uRound");
    uploadMesh(app.panelMesh, buildPanelQuad());
    MeshData copyQuad;
    copyQuad.vertices = {-1, 1, 0, -1, -1, 0, 1, 1, 0, 1, -1, 0};
    copyQuad.texCoords = {0, 1, 0, 0, 1, 1, 1, 0};
    copyQuad.drawMode = DRAW_MODE_TRIANGLES_STRIP;
    uploadMesh(app.copyMesh, copyQuad);
    glGenTextures(1, &app.panelTexture);
    glBindTexture(GL_TEXTURE_2D, app.panelTexture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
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
    destroyGpuMesh(app.panelMesh);
    destroyGpuMesh(app.copyMesh);
    if (app.panelTexture) glDeleteTextures(1, &app.panelTexture);
    if (app.panelProgram) glDeleteProgram(app.panelProgram);
    if (app.colorProgram) glDeleteProgram(app.colorProgram);
    app.panelTexture = app.panelProgram = app.colorProgram = 0;
    destroyGpuMesh(app.leftMesh);
    destroyGpuMesh(app.rightMesh);
    if (app.videoTexture) glDeleteTextures(1, &app.videoTexture);
    if (app.fbo) glDeleteFramebuffers(1, &app.fbo);
    if (app.videoProgram) glDeleteProgram(app.videoProgram);
    if (app.spinnerProgram) glDeleteProgram(app.spinnerProgram);
    app.videoTexture = app.fbo = app.videoProgram = app.spinnerProgram = 0;
}

void rebuildScreen(App &app);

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
    app.stereoMode = scene.stereoMode;
    app.flat = scene.flat;
    if (scene.flat) {
        app.screenAspect = scene.aspect;
        app.screenCurved = scene.curved;
        app.videoWidth = scene.videoWidth;
        app.videoHeight = scene.videoHeight;
        rebuildScreen(app);
    } else {
        uploadMesh(app.leftMesh, scene.left);
        uploadMesh(app.rightMesh, scene.right);
    }
    app.sceneReady = true;
    LOGI("Scene: %s, stereoMode=%d, vertices L/R=%d/%d", scene.flat ? "flat" : "sphere", scene.stereoMode,
         (int) app.leftMesh.count, (int) app.rightMesh.count);
}

void drawMesh(const GpuMesh &mesh) {
    glBindVertexArray(mesh.vao);
    glDrawArrays(mesh.mode, 0, mesh.count);
    glBindVertexArray(0);
}

void renderEye(App &app, GLuint colorTexture, int width, int height, const XrView &view, bool rightEye, bool videoLayer) {
    glBindFramebuffer(GL_FRAMEBUFFER, app.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTexture, 0);
    glViewport(0, 0, width, height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    // Video layer under this one: transparent, only the panel / ray / spinner are drawn here
    glClearColor(0, 0, 0, videoLayer ? 0 : 1);
    glClear(GL_COLOR_BUFFER_BIT);

    const Mat4 proj = projectionFromFov(view.fov, 0.1f, 200.0f);
    const bool showVideo = app.hasVideoFrame && app.sceneReady;

    // Until the first frame: just black (plus the spinner below)
    if (showVideo && !videoLayer) {
        // Flat screen is fixed in the room; spherical video stays centered on the eyes.
        Mat4 mvp = multiply(proj, viewFromPose(view.pose, app.flat));
        if (app.flat) {
            mvp = multiply(mvp, app.screenModel);
        }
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
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(app.spinnerProgram);
        glUniformMatrix4fv(app.spinnerMvpLoc, 1, GL_FALSE, mvp.m);
        glUniform1f(app.spinnerTimeLoc, time);
        drawMesh(app.spinnerMesh);
        glDisable(GL_BLEND);
    }

    if (app.panelVisible && app.panelTextureReady) {
        const Mat4 viewProj = multiply(proj, viewFromPose(view.pose, true));
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA); // premultiplied
        Mat4 mvp = multiply(viewProj, app.panelModel);
        glUseProgram(app.panelProgram);
        glUniformMatrix4fv(app.panelMvpLoc, 1, GL_FALSE, mvp.m);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, app.panelTexture);
        glUniform1i(app.panelSamplerLoc, 0);
        drawMesh(app.panelMesh);
        glBindTexture(GL_TEXTURE_2D, 0);

        if (app.rayValid) {
            const float line[6] = {app.rayStart.x, app.rayStart.y, app.rayStart.z, app.rayEnd.x, app.rayEnd.y, app.rayEnd.z};
            glUseProgram(app.colorProgram);
            glUniformMatrix4fv(app.colorMvpLoc, 1, GL_FALSE, viewProj.m);
            glBindVertexArray(0);
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, line);
            glUniform4f(app.colorColorLoc, 1, 1, 1, 0.45f);
            glUniform1f(app.colorPointSizeLoc, 1);
            glUniform1f(app.colorRoundLoc, 0);
            glLineWidth(3);
            glDrawArrays(GL_LINES, 0, 2);
            if (app.rayOnPanel) {
                glUniform4f(app.colorColorLoc, 1, 1, 1, 0.95f);
                glUniform1f(app.colorPointSizeLoc, 14);
                glUniform1f(app.colorRoundLoc, 1);
                glDrawArrays(GL_POINTS, 1, 1);
            }
            glDisableVertexAttribArray(0);
        }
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
    std::vector<const char *> extensions = {
            XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
            XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
    };
    uint32_t extCount = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> available(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, available.data());
    for (const XrExtensionProperties &ext : available) {
        if (strcmp(ext.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0) {
            app.cylinderSupported = true;
            extensions.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
        } else if (strcmp(ext.extensionName, XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME) == 0) {
            app.layerSettingsSupported = true;
            extensions.push_back(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
        }
    }
    LOGI("Extensions: cylinder layer %d, layer settings %d", app.cylinderSupported, app.layerSettingsSupported);

    XrInstanceCreateInfoAndroidKHR androidInfo{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    androidInfo.applicationVM = app.vm;
    androidInfo.applicationActivity = app.activity;

    XrInstanceCreateInfo createInfo{XR_TYPE_INSTANCE_CREATE_INFO};
    createInfo.next = &androidInfo;
    createInfo.enabledExtensionCount = (uint32_t) extensions.size();
    createInfo.enabledExtensionNames = extensions.data();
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

    XrSystemProperties systemProps{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_SUCCEEDED(xrGetSystemProperties(app.instance, app.systemId, &systemProps))) {
        app.maxSwapchainWidth = systemProps.graphicsProperties.maxSwapchainImageWidth;
        app.maxSwapchainHeight = systemProps.graphicsProperties.maxSwapchainImageHeight;
        LOGI("System: %s, max swapchain %ux%u", systemProps.systemName, app.maxSwapchainWidth, app.maxSwapchainHeight);
    }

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

bool createHandAction(App &app, const char *name, const char *localizedName, XrActionType type, XrAction *action) {
    XrActionCreateInfo info{XR_TYPE_ACTION_CREATE_INFO};
    info.actionType = type;
    info.countSubactionPaths = 2;
    info.subactionPaths = app.handPaths;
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

    XR_CHECK(xrStringToPath(app.instance, "/user/hand/left", &app.handPaths[0]));
    XR_CHECK(xrStringToPath(app.instance, "/user/hand/right", &app.handPaths[1]));
    if (!createHandAction(app, "trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT, &app.triggerAction) ||
        !createHandAction(app, "grip", "Grip", XR_ACTION_TYPE_FLOAT_INPUT, &app.gripAction) ||
        !createHandAction(app, "aim", "Aim", XR_ACTION_TYPE_POSE_INPUT, &app.aimAction) ||
        !createHandAction(app, "distance", "Screen distance", XR_ACTION_TYPE_FLOAT_INPUT, &app.distanceAction)) {
        return false;
    }

    struct Binding {
        XrAction action;
        const char *path;
    };
    const Binding bindings[] = {
            {app.exitAction, "/user/hand/right/input/b/click"},
            {app.exitAction, "/user/hand/left/input/y/click"},
            {app.triggerAction, "/user/hand/right/input/trigger/value"},
            {app.triggerAction, "/user/hand/left/input/trigger/value"},
            {app.gripAction, "/user/hand/right/input/squeeze/value"},
            {app.gripAction, "/user/hand/left/input/squeeze/value"},
            {app.aimAction, "/user/hand/right/input/aim/pose"},
            {app.aimAction, "/user/hand/left/input/aim/pose"},
            {app.distanceAction, "/user/hand/right/input/thumbstick/y"},
            {app.distanceAction, "/user/hand/left/input/thumbstick/y"},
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

XrVector3f rotate(const XrQuaternionf &q, const XrVector3f &v) {
    // v' = v + w*t + u x t, t = 2 (u x v)
    const XrVector3f u{q.x, q.y, q.z};
    const XrVector3f t{2 * (u.y * v.z - u.z * v.y), 2 * (u.z * v.x - u.x * v.z), 2 * (u.x * v.y - u.y * v.x)};
    return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y),
            v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
            v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

XrQuaternionf conjugate(const XrQuaternionf &q) {
    return {-q.x, -q.y, -q.z, q.w};
}

float length(const XrVector3f &v) {
    return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
}

// Model at pos facing the viewer's head, kept upright (no roll)
Mat4 facingModel(const XrVector3f &pos, const XrVector3f &head) {
    XrVector3f z{head.x - pos.x, head.y - pos.y, head.z - pos.z};
    const float dist = length(z);
    z = dist > 0.01f ? XrVector3f{z.x / dist, z.y / dist, z.z / dist} : XrVector3f{0, 0, 1};
    XrVector3f x{z.z, 0, -z.x}; // up x z
    const float xl = length(x);
    x = xl > 0.001f ? XrVector3f{x.x / xl, 0, x.z / xl} : XrVector3f{1, 0, 0};
    const XrVector3f y{z.y * x.z - z.z * x.y, z.z * x.x - z.x * x.z, z.x * x.y - z.y * x.x};
    Mat4 m{};
    m.m[0] = x.x; m.m[1] = x.y; m.m[2] = x.z;
    m.m[4] = y.x; m.m[5] = y.y; m.m[6] = y.z;
    m.m[8] = z.x; m.m[9] = z.y; m.m[10] = z.z;
    m.m[12] = pos.x; m.m[13] = pos.y; m.m[14] = pos.z; m.m[15] = 1;
    return m;
}

void updateScreenModel(App &app) {
    app.screenModel = facingModel(app.screenPos, app.headPos);
}

// In front of the user (horizontal direction of the gaze)
XrVector3f inFront(App &app, float distance, float drop) {
    XrVector3f f{app.headForward.x, 0, app.headForward.z};
    const float len = length(f);
    f = len > 0.01f ? XrVector3f{f.x / len, 0, f.z / len} : XrVector3f{0, 0, -1};
    return {app.headPos.x + f.x * distance, app.headPos.y - drop, app.headPos.z + f.z * distance};
}

// Flat screen mesh: the curved one is a cylinder around the viewer, its radius follows the screen distance
void rebuildScreen(App &app) {
    const XrVector3f d{app.screenPos.x - app.headPos.x, app.screenPos.y - app.headPos.y, app.screenPos.z - app.headPos.z};
    const float radius = app.screenCurved ? std::max(1.0f, length(d)) : 0;
    const MeshData mesh = buildScreen(app.screenAspect, radius);
    screenSize(app.screenAspect, &app.screenWidth, &app.screenHeight);
    uploadMesh(app.leftMesh, mesh);
    uploadMesh(app.rightMesh, mesh);
    app.screenRadius = radius;
}

void recenterScreen(App &app) {
    app.screenPos = inFront(app, SCREEN_DISTANCE, 0);
    updateScreenModel(app);
    if (app.flat && app.screenCurved) {
        rebuildScreen(app);
    }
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

    for (int hand = 0; hand < 2; hand++) {
        XrActionSpaceCreateInfo aimInfo{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        aimInfo.action = app.aimAction;
        aimInfo.subactionPath = app.handPaths[hand];
        aimInfo.poseInActionSpace.orientation.w = 1.0f;
        XR_CHECK(xrCreateActionSpace(app.session, &aimInfo, &app.aimSpaces[hand]));
    }
    updateScreenModel(app);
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
    app.colorFormat = format;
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
    if (app.videoSwapchain.handle != XR_NULL_HANDLE) xrDestroySwapchain(app.videoSwapchain.handle);
    app.videoSwapchain = Swapchain();
    for (XrSpace &space : app.aimSpaces) {
        if (space != XR_NULL_HANDLE) xrDestroySpace(space);
        space = XR_NULL_HANDLE;
    }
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

float handFloat(App &app, XrAction action, int hand) {
    XrActionStateGetInfo getInfo{XR_TYPE_ACTION_STATE_GET_INFO};
    getInfo.action = action;
    getInfo.subactionPath = app.handPaths[hand];
    XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
    if (XR_SUCCEEDED(xrGetActionStateFloat(app.session, &getInfo, &state)) && state.isActive) {
        return state.currentState;
    }
    return 0;
}

bool locateAim(App &app, int hand, XrTime time, XrPosef *pose) {
    XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(app.aimSpaces[hand], app.appSpace, time, &location))) {
        return false;
    }
    const XrSpaceLocationFlags needed = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
    if ((location.locationFlags & needed) != needed) {
        return false;
    }
    *pose = location.pose;
    return true;
}

constexpr float GRAB_PRESS = 0.6f;
constexpr float GRAB_RELEASE = 0.35f;
constexpr float GRAB_DRAG_ANGLE = 0.035f;   // ~2 degrees of controller rotation turn a trigger press into a drag
constexpr float GRAB_DRAG_MOVE = 0.02f;     // ...or 2 cm of movement
constexpr float SCREEN_MIN_DISTANCE = 0.6f;
constexpr float SCREEN_MAX_DISTANCE = 15.0f;
constexpr float DISTANCE_SPEED = 1.2f;      // share of the distance per second at full stick

void callJavaInt(App &app, jmethodID method, jint value) {
    app.env->CallVoidMethod(app.activity, method, value);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
    }
}

void setHover(App &app, int id) {
    if (app.hoverId != id) {
        app.hoverId = id;
        callJavaInt(app, app.onPanelHover, id);
    }
}

void showPanel(App &app, bool show) {
    if (app.panelVisible == show) {
        return;
    }
    app.panelVisible = show;
    app.panelActivity = std::chrono::steady_clock::now();
    if (show) {
        app.panelModel = facingModel(inFront(app, PANEL_DISTANCE, PANEL_DROP), app.headPos);
    } else {
        setHover(app, -1);
        app.rayOnPanel = false;
    }
    app.env->CallVoidMethod(app.activity, app.onPanelVisible, (jboolean) show);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
    }
}

// Short trigger click outside the panel's controls: show / hide the panel
void onScreenClick(App &app) {
    showPanel(app, !app.panelVisible);
}

// Ray of the active hand against the panel: hover, the dot, auto-hide
void updatePanelRay(App &app, XrTime displayTime) {
    app.rayValid = false;
    app.rayOnPanel = false;
    if (!app.panelVisible) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    XrPosef aim;
    int id = -1;
    if (locateAim(app, app.rayHand, displayTime, &aim)) {
        const XrVector3f o = aim.position;
        const XrVector3f d = rotate(aim.orientation, {0, 0, -1});
        app.rayValid = true;
        app.rayStart = o;
        app.rayEnd = {o.x + d.x * RAY_LENGTH, o.y + d.y * RAY_LENGTH, o.z + d.z * RAY_LENGTH};

        const float *m = app.panelModel.m;
        const XrVector3f X{m[0], m[1], m[2]}, Y{m[4], m[5], m[6]}, Z{m[8], m[9], m[10]}, P{m[12], m[13], m[14]};
        const float denom = d.x * Z.x + d.y * Z.y + d.z * Z.z;
        if (fabsf(denom) > 1e-4f) {
            const float t = ((P.x - o.x) * Z.x + (P.y - o.y) * Z.y + (P.z - o.z) * Z.z) / denom;
            if (t > 0) {
                const XrVector3f h{o.x + d.x * t, o.y + d.y * t, o.z + d.z * t};
                const XrVector3f r{h.x - P.x, h.y - P.y, h.z - P.z};
                const float u = (r.x * X.x + r.y * X.y + r.z * X.z) / PANEL_WIDTH + 0.5f;
                const float v = 0.5f - (r.x * Y.x + r.y * Y.y + r.z * Y.z) / PANEL_HEIGHT;
                if (u >= 0 && u <= 1 && v >= 0 && v <= 1) {
                    id = app.env->CallIntMethod(app.activity, app.panelHitTest, u, v);
                    if (app.env->ExceptionCheck()) {
                        app.env->ExceptionDescribe();
                        app.env->ExceptionClear();
                        id = -1;
                    }
                    if (id >= 0) {
                        app.rayOnPanel = true;
                        app.rayU = u;
                        app.rayV = v;
                        app.rayEnd = h;
                    }
                }
            }
        }
    }
    setHover(app, id);
    if (id >= 0 || app.panelPinned || app.grabHand >= 0) {
        app.panelActivity = now;
    } else if (std::chrono::duration<float>(now - app.panelActivity).count() > PANEL_HIDE_SECONDS) {
        showPanel(app, false);
    }
}

void updatePanelTexture(App &app) {
    if (!app.panelVisible) {
        return;
    }
    jboolean updated = app.env->CallBooleanMethod(app.activity, app.updatePanelTexture, (jint) app.panelTexture);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
        return;
    }
    if (updated) {
        app.panelTextureReady = true;
    }
}

void handleScreenGrab(App &app, XrTime displayTime) {
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(0.1f, std::chrono::duration<float>(now - app.lastInputTime).count());
    app.lastInputTime = now;

    // Continue / release the current grab
    if (app.grabHand >= 0) {
        const int hand = app.grabHand;
        const float value = handFloat(app, app.grabByTrigger ? app.triggerAction : app.gripAction, hand);
        if (value < GRAB_RELEASE) {
            if (app.grabByTrigger && !app.grabMoved) {
                onScreenClick(app);
            }
            app.grabHand = -1;
            if (app.flat && app.screenCurved) {
                rebuildScreen(app); // the curvature follows the new distance
            }
            return;
        }
        XrPosef aim;
        if (!locateAim(app, hand, displayTime, &aim)) {
            return;
        }
        const float stick = handFloat(app, app.distanceAction, hand);
        if (!app.grabMoved) {
            const XrQuaternionf &a = aim.orientation, &b = app.grabStartAim.orientation;
            const float dot = fabsf(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
            const float angle = 2 * acosf(std::min(1.0f, dot));
            const XrVector3f moved{aim.position.x - app.grabStartAim.position.x, aim.position.y - app.grabStartAim.position.y,
                                   aim.position.z - app.grabStartAim.position.z};
            if (!app.grabByTrigger || angle > GRAB_DRAG_ANGLE || length(moved) > GRAB_DRAG_MOVE || fabsf(stick) > 0.5f) {
                app.grabMoved = true;
            } else {
                return;
            }
        }
        // Thumbstick up = farther, down = closer (along the controller's ray)
        if (fabsf(stick) > 0.15f) {
            const float dist = length(app.grabOffset);
            const float newDist = std::max(SCREEN_MIN_DISTANCE,
                                           std::min(SCREEN_MAX_DISTANCE, dist * (1 + stick * DISTANCE_SPEED * dt)));
            if (dist > 0.001f) {
                const float k = newDist / dist;
                app.grabOffset = {app.grabOffset.x * k, app.grabOffset.y * k, app.grabOffset.z * k};
            }
        }
        const XrVector3f offset = rotate(aim.orientation, app.grabOffset);
        app.screenPos = {aim.position.x + offset.x, aim.position.y + offset.y, aim.position.z + offset.z};
        updateScreenModel(app);
        return;
    }

    // Start a grab: trigger or grip on either hand
    for (int hand = 0; hand < 2; hand++) {
        const float t = handFloat(app, app.triggerAction, hand);
        const float g = handFloat(app, app.gripAction, hand);
        if (t < GRAB_RELEASE && g < GRAB_RELEASE) {
            app.grabArmed[hand] = true;
        }
        const bool trigger = t > GRAB_PRESS;
        const bool grip = g > GRAB_PRESS;
        if (!app.grabArmed[hand] || (!trigger && !grip)) {
            continue;
        }
        app.grabArmed[hand] = false;
        if (app.rayHand != hand) {
            app.rayHand = hand; // the ray follows the hand in use
            updatePanelRay(app, displayTime);
        }
        if (trigger && !grip && app.panelVisible && app.rayOnPanel && app.hoverId >= 0) {
            app.panelActivity = std::chrono::steady_clock::now();
            app.env->CallVoidMethod(app.activity, app.onPanelClick, (jint) app.hoverId, app.rayU, app.rayV);
            if (app.env->ExceptionCheck()) {
                app.env->ExceptionDescribe();
                app.env->ExceptionClear();
            }
            return;
        }
        XrPosef aim;
        if (!app.flat || !locateAim(app, hand, displayTime, &aim)) {
            // Sphere: nothing to move, the trigger is a click
            if (trigger) {
                onScreenClick(app);
            }
            return;
        }
        app.grabHand = hand;
        app.grabByTrigger = trigger && !grip;
        app.grabMoved = false;
        app.grabStartAim = aim;
        // Screen center in the controller's space: the screen keeps its place on the ray while dragging
        const XrVector3f rel{app.screenPos.x - aim.position.x, app.screenPos.y - aim.position.y,
                             app.screenPos.z - aim.position.z};
        app.grabOffset = rotate(conjugate(aim.orientation), rel);
        return;
    }
}

void handleInput(App &app, XrTime displayTime) {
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
    if (pressed(app, app.modeAction)) {
        sendInput(app, INPUT_NEXT_MODE);
    }

    if (app.recenterRequested.exchange(false)) {
        recenterScreen(app);
    }
    updatePanelRay(app, displayTime);
    handleScreenGrab(app, displayTime);
    if (app.grabHand >= 0) {
        return; // the thumbstick is the distance while dragging, no seeking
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

bool latchVideoFrame(App &app) {
    jboolean updated = app.env->CallBooleanMethod(app.activity, app.updateVideoTexture);
    if (app.env->ExceptionCheck()) {
        app.env->ExceptionDescribe();
        app.env->ExceptionClear();
        return false;
    }
    if (updated && !app.hasVideoFrame) {
        LOGI("First video frame");
        app.hasVideoFrame = true;
    }
    return updated;
}

// --- Video layer ---

// Swapchain of the video's own size (with mipmaps) for the quad / cylinder layer
bool ensureVideoSwapchain(App &app) {
    if (app.videoWidth <= 0 || app.videoHeight <= 0 || !app.colorFormat) {
        return false;
    }
    int w = app.videoWidth, h = app.videoHeight;
    const float scale = std::min(1.0f, std::min((float) app.maxSwapchainWidth / w, (float) app.maxSwapchainHeight / h));
    w = std::max(2, (int) (w * scale)) & ~1;
    h = std::max(2, (int) (h * scale)) & ~1;
    Swapchain &sc = app.videoSwapchain;
    if (sc.handle != XR_NULL_HANDLE && sc.width == w && sc.height == h) {
        return true;
    }
    if (sc.handle != XR_NULL_HANDLE) {
        xrDestroySwapchain(sc.handle);
        sc = Swapchain();
    }
    app.videoLayerHasImage = false;

    uint32_t mips = 1;
    for (int size = std::max(w, h); size > 1; size >>= 1) {
        mips++;
    }
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    info.format = app.colorFormat;
    info.sampleCount = 1;
    info.width = (uint32_t) w;
    info.height = (uint32_t) h;
    info.faceCount = 1;
    info.arraySize = 1;
    info.mipCount = mips;
    if (XR_FAILED(xrCreateSwapchain(app.session, &info, &sc.handle))) {
        info.mipCount = 1; // no mipmaps then
        if (XR_FAILED(xrCreateSwapchain(app.session, &info, &sc.handle))) {
            LOGE("Can't create the video layer swapchain %dx%d", w, h);
            sc = Swapchain();
            app.videoWidth = 0; // don't retry every frame: draw into the eye buffers
            return false;
        }
    }
    sc.width = w;
    sc.height = h;
    sc.mips = info.mipCount;
    uint32_t imageCount = 0;
    xrEnumerateSwapchainImages(sc.handle, 0, &imageCount, nullptr);
    sc.images.resize(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(sc.handle, imageCount, &imageCount, (XrSwapchainImageBaseHeader *) sc.images.data());
    LOGI("Video layer: %dx%d, mips %u (video %dx%d)", w, h, sc.mips, app.videoWidth, app.videoHeight);
    return true;
}

// The current video frame 1:1 into the layer swapchain, then its mipmaps
void copyVideoToLayer(App &app) {
    Swapchain &sc = app.videoSwapchain;
    uint32_t imageIndex = 0;
    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex))) {
        return;
    }
    XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.handle, &waitInfo);

    const GLuint image = sc.images[imageIndex].image;
    glBindFramebuffer(GL_FRAMEBUFFER, app.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
    glViewport(0, 0, sc.width, sc.height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    Mat4 identity{};
    identity.m[0] = identity.m[5] = identity.m[10] = identity.m[15] = 1;
    glUseProgram(app.videoProgram);
    glUniformMatrix4fv(app.videoMvpLoc, 1, GL_FALSE, identity.m);
    glUniformMatrix3fv(app.videoTexMatrixLoc, 1, GL_FALSE, TEX_MATRIX_WHOLE);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, app.videoTexture);
    glUniform1i(app.videoSamplerLoc, 0);
    drawMesh(app.copyMesh);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (sc.mips > 1) {
        glBindTexture(GL_TEXTURE_2D, image);
        glGenerateMipmap(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.handle, &releaseInfo);
    app.videoLayerHasImage = true;
}

// Rotation of a column-major matrix with orthonormal axes
XrQuaternionf quatFromMatrix(const Mat4 &mat) {
    const float *m = mat.m;
    const float m00 = m[0], m11 = m[5], m22 = m[10];
    const float m01 = m[4], m02 = m[8], m10 = m[1], m12 = m[9], m20 = m[2], m21 = m[6];
    XrQuaternionf q;
    const float trace = m00 + m11 + m22;
    if (trace > 0) {
        const float s = sqrtf(trace + 1.0f) * 2;
        q = {(m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        const float s = sqrtf(1.0f + m00 - m11 - m22) * 2;
        q = {0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s};
    } else if (m11 > m22) {
        const float s = sqrtf(1.0f + m11 - m00 - m22) * 2;
        q = {(m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s};
    } else {
        const float s = sqrtf(1.0f + m22 - m00 - m11) * 2;
        q = {(m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s};
    }
    return q;
}

bool useVideoLayer(App &app) {
    return app.flat && app.sceneReady && app.hasVideoFrame && (!app.screenCurved || app.cylinderSupported) &&
           ensureVideoSwapchain(app);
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

    handleInput(app, frameState.predictedDisplayTime);
    applyPendingScene(app);
    const bool newFrame = latchVideoFrame(app);
    updatePanelTexture(app);

    const bool videoLayer = useVideoLayer(app);
    if (videoLayer && (newFrame || !app.videoLayerHasImage)) {
        copyVideoToLayer(app);
    }

    std::vector<XrCompositionLayerProjectionView> projectionViews;
    XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    std::vector<XrCompositionLayerBaseHeader *> layers;
    XrCompositionLayerQuad quads[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    XrCompositionLayerCylinderKHR cylinders[2] = {{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR},
                                                  {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR}};
    XrCompositionLayerSettingsFB layerSettings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
    layerSettings.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB;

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
            app.headPos = head;
            app.headForward = rotate(q, {0, 0, -1});

            projectionViews.resize(viewCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
            for (uint32_t i = 0; i < viewCount; i++) {
                Swapchain &sc = app.swapchains[i];
                uint32_t imageIndex = 0;
                XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                xrAcquireSwapchainImage(sc.handle, &acquireInfo, &imageIndex);
                XrSwapchainImageWaitInfo imageWaitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                imageWaitInfo.timeout = XR_INFINITE_DURATION;
                xrWaitSwapchainImage(sc.handle, &imageWaitInfo);

                renderEye(app, sc.images[imageIndex].image, sc.width, sc.height, app.views[i], i == 1, videoLayer);

                XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(sc.handle, &releaseInfo);

                projectionViews[i].pose = app.views[i].pose;
                projectionViews[i].fov = app.views[i].fov;
                projectionViews[i].subImage.swapchain = sc.handle;
                projectionViews[i].subImage.imageRect.offset = {0, 0};
                projectionViews[i].subImage.imageRect.extent = {sc.width, sc.height};
            }
            if (videoLayer && app.videoLayerHasImage) {
                // Video under the eye buffers: one layer for mono, one per eye for stereo
                const Swapchain &vsc = app.videoSwapchain;
                const int w = vsc.width, h = vsc.height;
                struct EyeRect {
                    XrEyeVisibility eye;
                    XrRect2Di rect;
                };
                EyeRect eyes[2];
                int eyeCount = 1;
                if (app.stereoMode == STEREO_MODE_LEFT_RIGHT) {
                    eyes[0] = {XR_EYE_VISIBILITY_LEFT, {{0, 0}, {w / 2, h}}};
                    eyes[1] = {XR_EYE_VISIBILITY_RIGHT, {{w / 2, 0}, {w / 2, h}}};
                    eyeCount = 2;
                } else if (app.stereoMode == STEREO_MODE_TOP_BOTTOM) {
                    // GL images: row 0 is the bottom, the left eye is the top half
                    eyes[0] = {XR_EYE_VISIBILITY_LEFT, {{0, h / 2}, {w, h / 2}}};
                    eyes[1] = {XR_EYE_VISIBILITY_RIGHT, {{0, 0}, {w, h / 2}}};
                    eyeCount = 2;
                } else {
                    eyes[0] = {XR_EYE_VISIBILITY_BOTH, {{0, 0}, {w, h}}};
                }
                const XrQuaternionf orientation = quatFromMatrix(app.screenModel);
                const bool curved = app.screenCurved && app.screenRadius > 0;
                for (int e = 0; e < eyeCount; e++) {
                    XrSwapchainSubImage subImage{};
                    subImage.swapchain = vsc.handle;
                    subImage.imageRect = eyes[e].rect;
                    subImage.imageArrayIndex = 0;
                    XrCompositionLayerBaseHeader *header;
                    if (curved) {
                        XrCompositionLayerCylinderKHR &c = cylinders[e];
                        c.space = app.appSpace;
                        c.eyeVisibility = eyes[e].eye;
                        c.subImage = subImage;
                        // The cylinder's pose is its axis (the viewer), the picture is at -Z from it
                        const float *m = app.screenModel.m;
                        c.pose.orientation = orientation;
                        c.pose.position = {app.screenPos.x + m[8] * app.screenRadius,
                                           app.screenPos.y + m[9] * app.screenRadius,
                                           app.screenPos.z + m[10] * app.screenRadius};
                        c.radius = app.screenRadius;
                        c.centralAngle = app.screenWidth / app.screenRadius;
                        c.aspectRatio = app.screenWidth / app.screenHeight;
                        header = reinterpret_cast<XrCompositionLayerBaseHeader *>(&c);
                    } else {
                        XrCompositionLayerQuad &q = quads[e];
                        q.space = app.appSpace;
                        q.eyeVisibility = eyes[e].eye;
                        q.subImage = subImage;
                        q.pose.orientation = orientation;
                        q.pose.position = app.screenPos;
                        q.size = {app.screenWidth, app.screenHeight};
                        header = reinterpret_cast<XrCompositionLayerBaseHeader *>(&q);
                    }
                    if (app.layerSettingsSupported) {
                        header->next = &layerSettings;
                    }
                    layers.push_back(header);
                }
                layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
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
                                                         jfloat aspect, jboolean curved, jint videoWidth,
                                                         jint videoHeight) {
    SceneConfig scene;
    scene.videoWidth = videoWidth;
    scene.videoHeight = videoHeight;
    scene.aspect = aspect > 0.1f ? aspect : 16.0f / 9.0f;
    scene.curved = curved;
    scene.stereoMode = stereoMode;
    scene.flat = true;
    postScene(reinterpret_cast<App *>(handle), std::move(scene));
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeRecenter(JNIEnv *, jclass, jlong handle) {
    reinterpret_cast<App *>(handle)->recenterRequested = true;
}

extern "C" JNIEXPORT void JNICALL
Java_com_liskovsoft_questvr_VrPlayerActivity_nativeSetPanelPinned(JNIEnv *, jclass, jlong handle, jboolean pinned) {
    reinterpret_cast<App *>(handle)->panelPinned = pinned;
}
