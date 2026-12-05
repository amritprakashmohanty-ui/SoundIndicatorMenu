// SoundIndicator - Mod Menu version (LeviLauncher Android native mod).
// Shows fading arrows toward nearby 3D sounds. Hooks FMOD + eglSwapBuffers
// through the game's import table, so it needs no game-version offsets.
// All settings appear in LeviLauncher's in-game Mod Menu.

#include "MyMod.h"

#include <pl/ModMenu.hpp>

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef R_AARCH64_ABS64
#define R_AARCH64_ABS64 257
#endif
#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif

namespace {

constexpr const char *kModuleId = "sound_indicator.main";

// Mod Menu entry. On some phones the launcher crashes inside pl::modmenu::registerModule.
// A guard file makes that happen at most ONCE: if the previous start died while registering,
// the menu is skipped from then on and the arrows keep working with default settings.
constexpr bool kUseModMenu = true;

// ------------------------------- settings ---------------------------------
// Every value below can be changed live from the Mod Menu.
namespace st {
std::atomic<bool> enabled{true};
std::atomic<bool> steps{true};        // footsteps
std::atomic<bool> combat{true};       // sword hits / attacks / swings that make a sound
std::atomic<bool> other{true};        // everything else (keep ON until names are tuned)
std::atomic<bool> ignoreMobs{true};   // hide sounds whose name contains "mob"
std::atomic<float> selfRadius{1.5f};  // hide sounds made this close to you (your own)
std::atomic<float> maxRange{32.0f};   // ignore sounds farther than this (blocks)
}  // namespace st

constexpr float kLifetime = 1.6f;      // seconds an arrow stays visible
constexpr int kMaxIndicators = 24;
constexpr float kRingRadius = 0.30f;   // fraction of screen height
constexpr float kArrowSize = 0.028f;   // fraction of screen height
constexpr bool kFlipRight = false;     // set true if left/right are mirrored
constexpr bool kLogNames = true;       // save new sound names to a text file

void logf(const char *fmt, ...) {
    using Fn = int (*)(int, const char *, const char *, ...);
    static Fn fn = (Fn)dlsym(RTLD_DEFAULT, "__android_log_print");
    if (!fn) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fn(4, "SoundIndicator", "%s", buf);
}

// --------------------------------- types ----------------------------------
struct FMOD_VECTOR { float x, y, z; };

using PlaySoundFn   = int (*)(void *, void *, void *, bool, void **);
using Set3DAttrFn   = int (*)(void *, const FMOD_VECTOR *, const FMOD_VECTOR *);
using Set3DListenFn = int (*)(void *, int, const FMOD_VECTOR *, const FMOD_VECTOR *,
                              const FMOD_VECTOR *, const FMOD_VECTOR *);
using GetNameFn     = int (*)(void *, char *, int);
using SwapFn        = EGLBoolean (*)(EGLDisplay, EGLSurface);

enum class Cat { Other, Step, Impact, Combat, Explosion };

struct Indicator { void *channel; FMOD_VECTOR pos; double born; Cat cat; };
struct ChannelInfo { Cat cat; double t; bool fresh; };
struct Listener { FMOD_VECTOR pos{0, 0, 0}, fwd{0, 0, 1}, up{0, 1, 0}; bool valid = false; };

std::mutex gMutex;
std::unordered_map<void *, ChannelInfo> gChannels;
std::vector<Indicator> gIndicators;
Listener gListener;

PlaySoundFn gPlaySound = nullptr;
Set3DAttrFn gSet3DAttr = nullptr;
Set3DListenFn gSet3DListen = nullptr;
GetNameFn gGetName = nullptr;
SwapFn gSwap = nullptr;

double nowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

Cat classify(const char *raw) {
    std::string n(raw);
    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return (char)tolower(c); });
    auto has = [&](const char *s) { return n.find(s) != std::string::npos; };
    if (st::ignoreMobs && has("mob")) return Cat::Impact;  // routed to "hidden" below
    if (has("fall")) return Cat::Impact;
    if (has("explo") || has("tnt") || has("fuse")) return Cat::Explosion;
    if (has("step") || has("walk") || has("sprint")) return Cat::Step;
    if (has("attack") || has("swing") || has("sweep") || has("nodamage") || has("hit") ||
        has("hurt") || has("damage") || has("crit") || has("knockback"))
        return Cat::Combat;
    return Cat::Other;
}

bool allowed(Cat c) {
    switch (c) {
        case Cat::Step: return st::steps;
        case Cat::Combat: return st::combat;
        case Cat::Impact: return false;  // mobs and fall damage: always hidden
        default: return st::other;
    }
}

void logName(const char *name, Cat cat) {
    static std::mutex m;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> lk(m);
    if (seen.size() > 600 || !seen.insert(name).second) return;
    static const char *cn[] = {"other", "step", "hidden", "combat", "explosion"};
    char pkg[128] = {0};
    if (FILE *f = fopen("/proc/self/cmdline", "r")) { fread(pkg, 1, sizeof(pkg) - 1, f); fclose(f); }
    std::string paths[3] = {
        std::string("/storage/emulated/0/Android/data/") + pkg + "/files/SoundIndicator_names.txt",
        "/storage/emulated/0/Download/SoundIndicator_names.txt",
        "/storage/emulated/0/SoundIndicator_names.txt"};
    for (auto &p : paths)
        if (FILE *f = fopen(p.c_str(), "a")) { fprintf(f, "%s | %s\n", cn[(int)cat], name); fclose(f); break; }
    logf("sound: %s (%s)", name, cn[(int)cat]);
}

// ---------------------------- FMOD / EGL hooks ----------------------------
int hkPlaySound(void *sys, void *sound, void *group, bool paused, void **outCh) {
    void *local = nullptr;
    void **target = outCh ? outCh : &local;
    int r = gPlaySound(sys, sound, group, paused, target);
    if (r == 0 && *target && st::enabled) {
        char name[256] = {0};
        Cat cat = Cat::Other;
        if (gGetName && sound && gGetName(sound, name, (int)sizeof(name)) == 0) {
            cat = classify(name);
            if (kLogNames) logName(name, cat);
        }
        std::lock_guard<std::mutex> lk(gMutex);
        double t = nowSec();
        if (gChannels.size() > 256) {
            for (auto it = gChannels.begin(); it != gChannels.end();)
                it = (t - it->second.t > 10.0) ? gChannels.erase(it) : std::next(it);
        }
        gChannels[*target] = ChannelInfo{cat, t, true};
    }
    return r;
}

int hkSet3DAttr(void *ctrl, const FMOD_VECTOR *pos, const FMOD_VECTOR *vel) {
    int r = gSet3DAttr(ctrl, pos, vel);
    if (pos && st::enabled) {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gChannels.find(ctrl);
        if (it != gChannels.end()) {
            double t = nowSec();
            if (it->second.fresh) {
                it->second.fresh = false;
                if (!allowed(it->second.cat)) return r;
                // Your OWN sounds are made where you stand RIGHT NOW. Decide here, at the
                // moment the sound starts, so walking away later cannot make them reappear.
                if (gListener.valid) {
                    float dx = pos->x - gListener.pos.x, dz = pos->z - gListener.pos.z;
                    if (std::sqrt(dx * dx + dz * dz) < st::selfRadius) return r;
                }
                if ((int)gIndicators.size() >= kMaxIndicators) gIndicators.erase(gIndicators.begin());
                gIndicators.push_back(Indicator{ctrl, *pos, t, it->second.cat});
            } else {
                for (auto &ind : gIndicators)
                    if (ind.channel == ctrl && t - ind.born < kLifetime) ind.pos = *pos;
            }
        }
    }
    return r;
}

int hkSet3DListen(void *sys, int idx, const FMOD_VECTOR *pos, const FMOD_VECTOR *vel,
                  const FMOD_VECTOR *fwd, const FMOD_VECTOR *up) {
    int r = gSet3DListen(sys, idx, pos, vel, fwd, up);
    if (idx == 0 && pos && fwd && up) {
        std::lock_guard<std::mutex> lk(gMutex);
        gListener.pos = *pos; gListener.fwd = *fwd; gListener.up = *up; gListener.valid = true;
    }
    return r;
}

// ------------------- GL / EGL loaded at runtime (no extra linking) ---------
#define GL_FUNCS(X)                                                                         \
    X(GLuint, glCreateShader, (GLenum))                                                     \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))        \
    X(void, glCompileShader, (GLuint))                                                      \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint *))                                       \
    X(void, glDeleteShader, (GLuint))                                                       \
    X(GLuint, glCreateProgram, ())                                                          \
    X(void, glAttachShader, (GLuint, GLuint))                                               \
    X(void, glLinkProgram, (GLuint))                                                        \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint *))                                      \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar *))                                \
    X(void, glGenVertexArrays, (GLsizei, GLuint *))                                         \
    X(void, glGenBuffers, (GLsizei, GLuint *))                                              \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))                       \
    X(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                       \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                         \
    X(GLboolean, glIsEnabled, (GLenum))                                                     \
    X(void, glGetIntegerv, (GLenum, GLint *))                                               \
    X(void, glGetBooleanv, (GLenum, GLboolean *))                                           \
    X(void, glUseProgram, (GLuint))                                                         \
    X(void, glBindVertexArray, (GLuint))                                                    \
    X(void, glBindBuffer, (GLenum, GLuint))                                                 \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                   \
    X(void, glDisable, (GLenum))                                                            \
    X(void, glEnable, (GLenum))                                                             \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                      \
    X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                          \
    X(void, glEnableVertexAttribArray, (GLuint))                                            \
    X(void, glDisableVertexAttribArray, (GLuint))                                           \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))

#define X(ret, name, args) ret(*p_##name) args = nullptr;
GL_FUNCS(X)
#undef X
EGLBoolean (*p_eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint *) = nullptr;

bool gGlReady = false, gGlFailed = false;

bool loadGl() {
    void *h = dlopen("libGLESv3.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = dlopen("libGLESv3.so", RTLD_NOW);
    void *e = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
    if (!e) e = dlopen("libEGL.so", RTLD_NOW);
    if (!h || !e) return false;
    bool ok = true;
#define X(ret, name, args)                                   \
    p_##name = (decltype(p_##name))dlsym(h, #name);          \
    if (!p_##name) ok = false;
    GL_FUNCS(X)
#undef X
    p_eglQuerySurface = (decltype(p_eglQuerySurface))dlsym(e, "eglQuerySurface");
    return ok && p_eglQuerySurface;
}

GLuint gProg = 0, gVao = 0, gVbo = 0;
GLint gUColor = -1;

GLuint compile(GLenum type, const char *src) {
    GLuint s = p_glCreateShader(type);
    p_glShaderSource(s, 1, &src, nullptr);
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { p_glDeleteShader(s); return 0; }
    return s;
}

bool initGl() {
    const char *vs = "#version 300 es\nlayout(location=0) in vec2 p;void main(){gl_Position=vec4(p,0.0,1.0);}";
    const char *fs = "#version 300 es\nprecision mediump float;uniform vec4 c;out vec4 o;void main(){o=c;}";
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return false;
    gProg = p_glCreateProgram();
    p_glAttachShader(gProg, v);
    p_glAttachShader(gProg, f);
    p_glLinkProgram(gProg);
    GLint ok = 0;
    p_glGetProgramiv(gProg, GL_LINK_STATUS, &ok);
    p_glDeleteShader(v);
    p_glDeleteShader(f);
    if (!ok) return false;
    gUColor = p_glGetUniformLocation(gProg, "c");
    p_glGenVertexArrays(1, &gVao);
    p_glGenBuffers(1, &gVbo);
    return gVao && gVbo && gUColor >= 0;
}

void drawTri(const float px[3], const float py[3], int w, int h, float r, float g, float b, float a) {
    float v[6];
    for (int i = 0; i < 3; i++) {
        v[i * 2] = px[i] / w * 2.0f - 1.0f;
        v[i * 2 + 1] = 1.0f - py[i] / h * 2.0f;
    }
    p_glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STREAM_DRAW);
    p_glUniform4f(gUColor, r, g, b, a);
    p_glDrawArrays(GL_TRIANGLES, 0, 3);
}

void colorFor(Cat c, float &r, float &g, float &b) {
    switch (c) {
        case Cat::Step: r = 0.35f; g = 0.75f; b = 1.00f; break;       // blue
        case Cat::Combat: r = 1.00f; g = 0.90f; b = 0.20f; break;     // yellow
        case Cat::Explosion: r = 1.00f; g = 0.25f; b = 0.25f; break;  // red
        default: r = 1.00f; g = 1.00f; b = 1.00f; break;              // white
    }
}

void drawOverlay(EGLDisplay dpy, EGLSurface surf) {
    if (gGlFailed || !st::enabled) return;

    std::vector<Indicator> list;
    Listener L;
    double now = nowSec();
    {
        std::lock_guard<std::mutex> lk(gMutex);
        gIndicators.erase(std::remove_if(gIndicators.begin(), gIndicators.end(),
                                         [&](const Indicator &i) { return now - i.born > kLifetime; }),
                          gIndicators.end());
        list = gIndicators;
        L = gListener;
    }
    if (list.empty() || !L.valid) return;

    if (!gGlReady) {
        if (!loadGl()) { gGlFailed = true; logf("overlay disabled: GL functions missing"); return; }
        gGlReady = true;
    }

    EGLint w = 0, h = 0;
    p_eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
    p_eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
    if (w <= 0 || h <= 0) return;

    float fx = L.fwd.x, fz = L.fwd.z, fl = std::sqrt(fx * fx + fz * fz);
    if (fl < 1e-4f) return;
    fx /= fl; fz /= fl;
    float rx = -fz, rz = fx;
    if (kFlipRight) { rx = -rx; rz = -rz; }

    GLint prog, arrBuf, vao, vp[4], sRGB, dRGB, sA, dA;
    GLboolean blend = p_glIsEnabled(GL_BLEND), depth = p_glIsEnabled(GL_DEPTH_TEST),
              cull = p_glIsEnabled(GL_CULL_FACE), scis = p_glIsEnabled(GL_SCISSOR_TEST),
              sten = p_glIsEnabled(GL_STENCIL_TEST), cm[4];
    p_glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    p_glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &arrBuf);
    p_glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    p_glGetIntegerv(GL_VIEWPORT, vp);
    p_glGetIntegerv(GL_BLEND_SRC_RGB, &sRGB);
    p_glGetIntegerv(GL_BLEND_DST_RGB, &dRGB);
    p_glGetIntegerv(GL_BLEND_SRC_ALPHA, &sA);
    p_glGetIntegerv(GL_BLEND_DST_ALPHA, &dA);
    p_glGetBooleanv(GL_COLOR_WRITEMASK, cm);

    if (!gProg && !initGl()) {
        gGlFailed = true;
        logf("overlay disabled: GL init failed");
        p_glUseProgram(prog);
        p_glBindVertexArray(vao);
        return;
    }

    p_glViewport(0, 0, w, h);
    p_glDisable(GL_DEPTH_TEST);
    p_glDisable(GL_CULL_FACE);
    p_glDisable(GL_SCISSOR_TEST);
    p_glDisable(GL_STENCIL_TEST);
    p_glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    p_glEnable(GL_BLEND);
    p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    p_glUseProgram(gProg);
    p_glBindVertexArray(gVao);
    p_glBindBuffer(GL_ARRAY_BUFFER, gVbo);
    p_glEnableVertexAttribArray(0);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    const float cx = w * 0.5f, cy = h * 0.5f, R = h * kRingRadius;
    const float maxRange = st::maxRange;

    for (const auto &s : list) {
        float dx = s.pos.x - L.pos.x, dy = s.pos.y - L.pos.y, dz = s.pos.z - L.pos.z;
        float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (dist > maxRange) continue;

        float side = dx * rx + dz * rz;
        float ahead = dx * fx + dz * fz;
        float ang = std::atan2(side, ahead);
        float ux = std::sin(ang), uy = -std::cos(ang);
        float vx = -uy, vy = ux;

        float age = (float)(now - s.born) / kLifetime;
        float nearF = 1.0f - dist / maxRange;
        float alpha = (1.0f - age) * (0.45f + 0.55f * nearF);
        float sz = h * kArrowSize * (0.8f + 0.7f * nearF);

        float px[3] = {cx + ux * (R + sz), cx + ux * (R - sz * 0.6f) + vx * sz * 0.8f,
                       cx + ux * (R - sz * 0.6f) - vx * sz * 0.8f};
        float py[3] = {cy + uy * (R + sz), cy + uy * (R - sz * 0.6f) + vy * sz * 0.8f,
                       cy + uy * (R - sz * 0.6f) - vy * sz * 0.8f};
        float ox[3], oy[3];
        for (int i = 0; i < 3; i++) {
            ox[i] = cx + ux * R + (px[i] - cx - ux * R) * 1.35f;
            oy[i] = cy + uy * R + (py[i] - cy - uy * R) * 1.35f;
        }
        drawTri(ox, oy, w, h, 0.0f, 0.0f, 0.0f, alpha * 0.6f);
        float r, g, b;
        colorFor(s.cat, r, g, b);
        drawTri(px, py, w, h, r, g, b, alpha);
    }

    p_glDisableVertexAttribArray(0);
    p_glBindBuffer(GL_ARRAY_BUFFER, (GLuint)arrBuf);
    p_glBindVertexArray((GLuint)vao);
    p_glUseProgram((GLuint)prog);
    p_glBlendFuncSeparate(sRGB, dRGB, sA, dA);
    p_glColorMask(cm[0], cm[1], cm[2], cm[3]);
    if (!blend) p_glDisable(GL_BLEND);
    if (depth) p_glEnable(GL_DEPTH_TEST);
    if (cull) p_glEnable(GL_CULL_FACE);
    if (scis) p_glEnable(GL_SCISSOR_TEST);
    if (sten) p_glEnable(GL_STENCIL_TEST);
    p_glViewport(vp[0], vp[1], vp[2], vp[3]);
}

EGLBoolean hkSwap(EGLDisplay dpy, EGLSurface surf) {
    drawOverlay(dpy, surf);
    return gSwap(dpy, surf);
}

// ------------------------- import-table (GOT) patching ---------------------
struct Module {
    uintptr_t base = 0;
    const ElfW(Phdr) *phdr = nullptr;
    int phnum = 0;
    bool found = false;
};

int phdrCb(dl_phdr_info *info, size_t, void *data) {
    auto *m = static_cast<Module *>(data);
    if (info->dlpi_name && std::strstr(info->dlpi_name, "libminecraftpe.so")) {
        m->base = info->dlpi_addr; m->phdr = info->dlpi_phdr; m->phnum = info->dlpi_phnum; m->found = true;
        return 1;
    }
    return 0;
}

int patchImport(const Module &m, const char *sym, void *hook, void **orig) {
    const ElfW(Dyn) *dyn = nullptr;
    for (int i = 0; i < m.phnum; i++)
        if (m.phdr[i].p_type == PT_DYNAMIC) { dyn = (const ElfW(Dyn) *)(m.base + m.phdr[i].p_vaddr); break; }
    if (!dyn) return 0;

    auto fix = [&](uintptr_t p) { return p < m.base ? m.base + p : p; };
    const ElfW(Sym) *symtab = nullptr;
    const char *strtab = nullptr;
    const ElfW(Rela) *jmprel = nullptr, *rela = nullptr;
    size_t jmpsz = 0, relasz = 0;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
            case DT_SYMTAB: symtab = (const ElfW(Sym) *)fix(dyn->d_un.d_ptr); break;
            case DT_STRTAB: strtab = (const char *)fix(dyn->d_un.d_ptr); break;
            case DT_JMPREL: jmprel = (const ElfW(Rela) *)fix(dyn->d_un.d_ptr); break;
            case DT_PLTRELSZ: jmpsz = dyn->d_un.d_val; break;
            case DT_RELA: rela = (const ElfW(Rela) *)fix(dyn->d_un.d_ptr); break;
            case DT_RELASZ: relasz = dyn->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return 0;

    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int patched = 0;
    auto scan = [&](const ElfW(Rela) *r, size_t bytes) {
        if (!r) return;
        for (size_t i = 0; i < bytes / sizeof(ElfW(Rela)); i++) {
            unsigned type = ELF64_R_TYPE(r[i].r_info);
            if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT && type != R_AARCH64_ABS64) continue;
            unsigned si = ELF64_R_SYM(r[i].r_info);
            if (!si || std::strcmp(strtab + symtab[si].st_name, sym) != 0) continue;
            void **got = (void **)(m.base + r[i].r_offset);
            uintptr_t pg = (uintptr_t)got & ~(page - 1);
            if (mprotect((void *)pg, page, PROT_READ | PROT_WRITE) != 0) continue;
            if (*got == hook) continue;
            if (!*orig) *orig = *got;  // chain with whatever was there (other mods included)
            *got = hook;
            patched++;
        }
    };
    scan(jmprel, jmpsz);
    scan(rela, relasz);
    return patched;
}

bool tryInstall() {
    Module m;
    dl_iterate_phdr(phdrCb, &m);
    if (!m.found) return false;

    void *fmod = dlopen("libfmod.so", RTLD_NOW | RTLD_NOLOAD);
    if (!fmod) fmod = dlopen("libfmod.so", RTLD_NOW);
    if (fmod && !gGetName) gGetName = (GetNameFn)dlsym(fmod, "_ZN4FMOD5Sound7getNameEPci");

    static bool okPlay = false, okAttr = false, okListen = false, okSwap = false;
    if (!okPlay)
        okPlay = patchImport(m, "_ZN4FMOD6System9playSoundEPNS_5SoundEPNS_12ChannelGroupEbPPNS_7ChannelE",
                             (void *)hkPlaySound, (void **)&gPlaySound) > 0;
    if (!okAttr)
        okAttr = patchImport(m, "_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_",
                             (void *)hkSet3DAttr, (void **)&gSet3DAttr) > 0;
    if (!okListen)
        okListen = patchImport(m, "_ZN4FMOD6System23set3DListenerAttributesEiPK11FMOD_VECTORS3_S3_S3_",
                               (void *)hkSet3DListen, (void **)&gSet3DListen) > 0;
    if (!okSwap)
        okSwap = patchImport(m, "eglSwapBuffers", (void *)hkSwap, (void **)&gSwap) > 0;
    logf("patched: playSound=%d set3DAttributes=%d listener=%d swap=%d", okPlay, okAttr, okListen, okSwap);
    return okPlay && okAttr && okListen && okSwap;
}

std::atomic<bool> gInstallStarted{false};

void startInstall() {
    if (gInstallStarted.exchange(true)) return;
    std::thread([] {
        for (int i = 0; i < 600; i++) {  // retry for up to 60 s
            if (tryInstall()) { logf("installed"); return; }
            usleep(100 * 1000);
        }
        logf("install failed");
    }).detach();
}

// ------------------------- crash guard for the menu ------------------------
std::string guardPath(const char *name) {
    char pkg[128] = {0};
    if (FILE *f = fopen("/proc/self/cmdline", "r")) { fread(pkg, 1, sizeof(pkg) - 1, f); fclose(f); }
    if (!pkg[0]) strcpy(pkg, "org.levimc.launcher");
    return std::string("/data/data/") + pkg + "/cache/" + name;
}
bool fileExists(const std::string &p) { return access(p.c_str(), F_OK) == 0; }
void touch(const std::string &p) { if (FILE *f = fopen(p.c_str(), "w")) fclose(f); }

// -------------------------------- Mod Menu --------------------------------
bool asBool(std::string_view v) { return v == "true" || v == "1" || v == "on" || v == "True"; }

void onToggle(std::string_view, bool enabled) {
    st::enabled = enabled;
    if (!enabled) {
        std::lock_guard<std::mutex> lk(gMutex);
        gIndicators.clear();
    }
}

void onConfigChanged(std::string_view, std::string_view key, std::string_view value) {
    std::string v(value);
    if (key == "steps") st::steps = asBool(value);
    else if (key == "combat") st::combat = asBool(value);
    else if (key == "other") st::other = asBool(value);
    else if (key == "ignoreMobs") st::ignoreMobs = asBool(value);
    else if (key == "selfRadius") st::selfRadius = std::clamp((float)std::atof(v.c_str()), 0.0f, 8.0f);
    else if (key == "maxRange") st::maxRange = std::clamp((float)std::atof(v.c_str()), 4.0f, 128.0f);
}

}  // namespace

namespace clange_me {

ClangeMeMod &ClangeMeMod::instance() {
    static ClangeMeMod inst;
    return inst;
}

ClangeMeMod::ClangeMeMod() : mSelf(*ll::mod::NativeMod::current()) {}

bool ClangeMeMod::load() { return true; }

bool ClangeMeMod::enable() {
    st::enabled = true;
    startInstall();

    const std::string trying = guardPath("SoundIndicator_menu_trying");
    const std::string blocked = guardPath("SoundIndicator_menu_blocked");
    bool useMenu = kUseModMenu && !fileExists(blocked);
    if (useMenu && fileExists(trying)) {
        // The previous start crashed while registering the menu entry: never try again.
        rename(trying.c_str(), blocked.c_str());
        logf("menu registration crashed last time; menu disabled on this device");
        useMenu = false;
    }
    if (useMenu) {
        touch(trying);
        bool ok = pl::modmenu::ModuleBuilder(kModuleId, "Sound Indicator")
                      .modId(getSelf().getId())
                      .description("Arrows that point toward nearby sounds (accessibility).")
                      .defaultEnabled(true)
                      .onToggle(onToggle)
                      .onConfigChanged(onConfigChanged)
                      .config("steps", "Footsteps", pl::modmenu::ConfigType::Toggle, "true", "0", "1")
                      .config("combat", "Sword / combat sounds", pl::modmenu::ConfigType::Toggle, "true", "0", "1")
                      .config("other", "Other sounds", pl::modmenu::ConfigType::Toggle, "true", "0", "1")
                      .config("ignoreMobs", "Hide mob sounds", pl::modmenu::ConfigType::Toggle, "true", "0", "1")
                      .config("selfRadius", "Hide my own sounds (radius)", pl::modmenu::ConfigType::SliderFloat,
                              "1.5", "0.0", "6.0")
                      .config("maxRange", "Max distance", pl::modmenu::ConfigType::SliderInt, "32", "8", "64")
                      .registerModule();
        if (!ok) logf("Mod Menu registration failed; arrows still work with default settings");
    
        unlink(trying.c_str());  // reached only if registerModule returned normally
    }
    return true;  // never fail the mod just because the menu entry could not be added
}

bool ClangeMeMod::disable() {
    st::enabled = false;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        gIndicators.clear();
    }
    if (kUseModMenu) pl::modmenu::unregisterModule(kModuleId);
    return true;
}

bool ClangeMeMod::unload() { return true; }

}  // namespace clange_me
