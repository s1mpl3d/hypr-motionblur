// Motion blur por fluxo óptico numa janela (padrão: Sober), feito no compositor.
// A cada commit novo da janela: luma 1/4 e 1/16 -> block matching 1/16 -> refino 1/4 (+subpixel)
// -> blur direcional; a textura resultante substitui a do cliente só durante o draw.
// Hook baseado no Hypr-DarkWindow (MIT, micha4w).

#include <any>
#include <cstring>
#include <memory>
#include <optional>
#include <regex>
#include <unordered_map>
#include <sstream>
#include <vector>
#include <string>
extern "C" {
#include <lua.h>
}

#define private   public
#define protected public
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/helpers/time/Time.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/render/ElementRenderer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/gl/GLTexture.hpp>
#include <hyprland/src/render/pass/SurfacePassElement.hpp>
#undef protected
#undef private

// Ajustes (mesmos do RobloxFX.fx)
static float g_shutter = 1.f;        // força: fração de 1 frame em TARGET_FPS (0.5 = shutter 180°); hl.plugin.motionblur.strength(x)
constexpr float TARGET_FPS = 60.f;
constexpr float MAX_BLUR_PX = 128.f;
constexpr float MIN_CONTRAST = 0.02f;
constexpr float SHARPNESS = 0.5f;       // CAS, 0..1
constexpr float VIBRANCE = 0.2f;        // -1..1
constexpr float CONTRAST = 0.15f;       // curva S, 0..1
constexpr float BLOOM_THRESHOLD = 0.7f; // luma a partir da qual brilha
constexpr float BLOOM_INTENSITY = 0.3f;

static HANDLE g_handle;
static std::regex g_class{"org\\.vinegarhq\\.Sober"};
static std::unordered_map<std::string, bool> g_classMatch; // cache: regex por draw é caro

// regex inválida: mantém a anterior
static void setClass(const char* re) {
    try {
        g_class = std::regex(re);
        g_classMatch.clear();
    } catch (const std::regex_error& e) { Log::logger->log(Log::ERR, "motionblur", "regex inválida '{}': {}", re, e.what()); }
}

static bool classMatches(const std::string& cls) {
    auto it = g_classMatch.find(cls);
    if (it == g_classMatch.end())
        it = g_classMatch.emplace(cls, std::regex_match(cls, g_class)).first;
    return it->second;
}
static bool g_enabled = true;
static bool g_post = false; // cor/nitidez/bloom, opcional
static bool g_hud = true;   // rejeita amostras paradas no blur

// ---------------- GL ----------------

static const char* VS = R"(#version 300 es
out vec2 uv;
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

static const char* FS_HEAD = R"(
precision highp float;
precision highp int;
in vec2 uv;
out vec4 o;
uniform vec2 px; // tamanho de 1 pixel da resolução cheia, em UV
uniform float minContrast;
float Luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
)";

static const char* FS_COPY_2D = "uniform sampler2D src;\nvoid main() { o = vec4(texture(src, uv).rgb, 1.0); }\n";
static const char* FS_COPY_EXT = "uniform samplerExternalOES src;\nvoid main() { o = vec4(texture(src, uv).rgb, 1.0); }\n";

// CAS + vibrance + contraste (mesmo do RobloxFX.fx)
static const char* FS_GRADE = R"(
uniform sampler2D src;
uniform float sharp, vib, con;
vec3 P(float x, float y) { return texture(src, uv + vec2(x, y) * px).rgb; }
void main() {
    vec3 b = P(0.0, -1.0), d = P(-1.0, 0.0), e = P(0.0, 0.0), f = P(1.0, 0.0), h = P(0.0, 1.0);
    vec3 mn = min(min(min(b, d), min(f, h)), e), mx = max(max(max(b, d), max(f, h)), e);
    vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / max(mx, vec3(1e-5)), 0.0, 1.0));
    vec3 w = amp * (-1.0 / mix(8.0, 5.0, sharp));
    vec3 c = clamp((b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w), 0.0, 1.0);
    float l = Luma(c), sat = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
    c = clamp(mix(vec3(l), c, 1.0 + vib * (1.0 - sign(vib) * sat)), 0.0, 1.0);
    o = vec4(mix(c, c * c * (3.0 - 2.0 * c), con), 1.0);
}
)";

// bloom: média 4x4 com threshold suave -> gaussiana separável em 1/4
static const char* FS_BRIGHT = R"(
uniform sampler2D color;
uniform float thr;
void main() {
    vec3 c = 0.25 * (texture(color, uv + vec2(-px.x, -px.y)).rgb + texture(color, uv + vec2(px.x, -px.y)).rgb
                   + texture(color, uv + vec2(-px.x,  px.y)).rgb + texture(color, uv + vec2(px.x,  px.y)).rgb);
    float l = Luma(c);
    o = vec4(c * max(l - thr, 0.0) / max(l, 1e-4), 1.0);
}
)";

static const char* FS_GAUSS = R"(
uniform sampler2D src;
uniform vec2 dir; // passo em UV
void main() {
    float wt[5] = float[](0.2270270, 0.1945946, 0.1216216, 0.0540541, 0.0162162);
    vec3 acc = texture(src, uv).rgb * wt[0];
    for (int i = 1; i < 5; i++)
        acc += (texture(src, uv + dir * float(i)).rgb + texture(src, uv - dir * float(i)).rgb) * wt[i];
    o = vec4(acc, 1.0);
}
)";

static const char* FS_LUMA4 = R"(
uniform sampler2D color;
void main() {
    o = vec4(0.25 * (Luma(texture(color, uv + vec2(-px.x, -px.y)).rgb) + Luma(texture(color, uv + vec2(px.x, -px.y)).rgb)
                   + Luma(texture(color, uv + vec2(-px.x,  px.y)).rgb) + Luma(texture(color, uv + vec2(px.x,  px.y)).rgb)));
}
)";

static const char* FS_LUMA16 = R"(
uniform sampler2D cur4;
void main() {
    vec2 d = px * 4.0;
    o = vec4(0.25 * (texture(cur4, uv + vec2(-d.x, -d.y)).r + texture(cur4, uv + vec2(d.x, -d.y)).r
                   + texture(cur4, uv + vec2(-d.x,  d.y)).r + texture(cur4, uv + vec2(d.x,  d.y)).r));
}
)";

static const char* FS_COST = R"(
float c[9];
float lo, hi;
void LoadPatch(sampler2D cur, vec2 ts) {
    lo = 1.0; hi = 0.0;
    for (int i = 0; i < 9; i++) {
        c[i] = texture(cur, uv + vec2(i % 3 - 1, i / 3 - 1) * ts).r;
        lo = min(lo, c[i]); hi = max(hi, c[i]);
    }
}
float Cost(sampler2D prev, vec2 d, vec2 ts) {
    float s = 0.0;
    for (int i = 0; i < 9; i++)
        s += abs(c[i] - texture(prev, uv + vec2(i % 3 - 1, i / 3 - 1) * ts + d).r);
    return s;
}
)";

static const char* FS_FLOW16 = R"(
uniform sampler2D cur16, prev16;
void main() {
    vec2 ts = px * 16.0;
    LoadPatch(cur16, ts);
    if (hi - lo < minContrast) { o = vec4(0.0); return; }
    float best = 1e9; vec2 bd = vec2(0.0);
    for (int y = -4; y <= 4; y++)
    for (int x = -4; x <= 4; x++) {
        vec2 d = vec2(x, y) * ts;
        float k = Cost(prev16, d, ts) + 0.004 * length(vec2(x, y)); // viés pra vetor zero
        if (k < best) { best = k; bd = d; }
    }
    o = vec4(bd, 0.0, 0.0);
}
)";

static const char* FS_FLOW4 = R"(
uniform sampler2D cur4, prev4, flow16;
void main() {
    vec2 ts = px * 4.0;
    LoadPatch(cur4, ts);
    if (hi - lo < minContrast) { o = vec4(0.0); return; }
    vec2 d0 = texture(flow16, uv).xy;
    float best = Cost(prev4, vec2(0.0), ts); vec2 bd = vec2(0.0); // candidato estático
    for (int y = -2; y <= 2; y++)
    for (int x = -2; x <= 2; x++) {
        vec2 d = d0 + vec2(x, y) * ts;
        float k = Cost(prev4, d, ts);
        if (k < best) { best = k; bd = d; }
    }
    float cxm = Cost(prev4, bd - vec2(ts.x, 0.0), ts), cxp = Cost(prev4, bd + vec2(ts.x, 0.0), ts);
    float cym = Cost(prev4, bd - vec2(0.0, ts.y), ts), cyp = Cost(prev4, bd + vec2(0.0, ts.y), ts);
    float dx = cxm - 2.0 * best + cxp, dy = cym - 2.0 * best + cyp;
    vec2 sub = vec2(dx > 1e-5 ? 0.5 * (cxm - cxp) / dx : 0.0, dy > 1e-5 ? 0.5 * (cym - cyp) / dy : 0.0);
    o = vec4(bd + clamp(sub, -0.5, 0.5) * ts, 0.0, 0.0);
}
)";

static const char* FS_BLUR = R"(
uniform sampler2D color, flow4, bloom;
uniform float scale, maxBlurPx, bloomI, hud;
void main() {
    vec3 glow = bloomI > 0.0 ? texture(bloom, uv).rgb * bloomI : vec3(0.0); // bloom pode estar sem dado
    vec2 f0 = texture(flow4, uv).xy;
    vec2 v = f0 * scale;
    float L = length(v / px);
    if (L < 1.0) { o = vec4(texture(color, uv).rgb + glow, 1.0); return; }
    if (L > maxBlurPx) v *= maxBlurPx / L;
    // hud: descarta amostras que se movem menos da metade do pixel atual (HUD parado não vaza pro fundo)
    float minF = hud > 0.5 ? 0.5 * length(f0) : -1.0;
    vec3 acc = vec3(0.0);
    float wsum = 0.0;
    for (int i = 0; i < 16; i++) {
        vec2 t = uv + v * ((float(i) + 0.5) / 16.0 - 0.5);
        float w = step(minF, length(texture(flow4, t).xy));
        acc += texture(color, t).rgb * w;
        wsum += w;
    }
    o = vec4((wsum > 0.0 ? acc / wsum : texture(color, uv).rgb) + glow, 1.0);
}
)";

static GLuint compile(const std::string& fsBody, bool external = false) {
    std::string fs = std::string("#version 300 es\n") + (external ? "#extension GL_OES_EGL_image_external_essl3 : require\n" : "") + FS_HEAD + fsBody;
    auto sh = [](GLenum type, const std::string& src) {
        GLuint s = glCreateShader(type);
        const char* p = src.c_str();
        glShaderSource(s, 1, &p, nullptr);
        glCompileShader(s);
        GLint ok;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048];
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            Log::logger->log(Log::ERR, "motionblur", "shader: {}", log);
        }
        return s;
    };
    GLuint p = glCreateProgram();
    GLuint v = sh(GL_VERTEX_SHADER, VS), f = sh(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        Log::logger->log(Log::ERR, "motionblur", "link: {}", log);
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

struct STex {
    GLuint id = 0, fb = 0;
    int w = 0, h = 0;
};


// GL compartilhado entre janelas
static struct {
    bool init = false, broken = false;
    GLuint copy2D, copyExt, grade, bright, gauss, luma4, luma16, flow16, flow4, blur, vao;
} G;

// estado por superfície (o Sober abre janelas separadas, ex.: "Servidores")
struct SSurf {
    WP<CWLSurfaceResource> surface;
    CHyprSignalListener commitListener;
    uint64_t commits = 0, processed = ~0ull;
    Time::steady_tp lastFrame = Time::steadyNow();
    float fps = 60.f;

    int w = 0, h = 0;
    STex raw, color, cur4, prev4, cur16, prev16, fl16, fl4, bl4a, bl4b, outT;
    SP<Render::GL::CGLTexture> out;

    ~SSurf() {
        for (STex* t : {&raw, &color, &cur4, &prev4, &cur16, &prev16, &fl16, &fl4, &bl4a, &bl4b, &outT}) {
            if (t->fb) glDeleteFramebuffers(1, &t->fb);
            if (t->id && t != &outT) glDeleteTextures(1, &t->id); // outT.id pertence a `out`
        }
    }
};
static std::unordered_map<CWLSurfaceResource*, std::unique_ptr<SSurf>> g_surfs;

static void makeTex(STex& t, int w, int h, GLenum fmt, GLenum filter) {
    if (t.fb) glDeleteFramebuffers(1, &t.fb);
    if (t.id) glDeleteTextures(1, &t.id);
    t.w = std::max(1, w);
    t.h = std::max(1, h);
    glGenTextures(1, &t.id);
    glBindTexture(GL_TEXTURE_2D, t.id);
    glTexStorage2D(GL_TEXTURE_2D, 1, fmt, t.w, t.h);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &t.fb);
    glBindFramebuffer(GL_FRAMEBUFFER, t.fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.id, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        Log::logger->log(Log::ERR, "motionblur", "FBO incompleto (formato {:x})", fmt);
        G.broken = true;
    }
}

// chamar só com o estado GL salvo (mexe em binds)
static void resize(SSurf& s, int w, int h) {
    s.w = w;
    s.h = h;
    // prev* são trocados com cur* a cada frame (ping-pong), por isso mesmo formato
    makeTex(s.raw, w, h, GL_RGBA8, GL_LINEAR);
    makeTex(s.color, w, h, GL_RGBA8, GL_LINEAR);
    makeTex(s.bl4a, w / 4, h / 4, GL_RGBA16F, GL_LINEAR);
    makeTex(s.bl4b, w / 4, h / 4, GL_RGBA16F, GL_LINEAR);
    makeTex(s.cur4, w / 4, h / 4, GL_R16F, GL_LINEAR);
    makeTex(s.prev4, w / 4, h / 4, GL_R16F, GL_LINEAR);
    makeTex(s.cur16, w / 16, h / 16, GL_R16F, GL_LINEAR);
    makeTex(s.prev16, w / 16, h / 16, GL_R16F, GL_LINEAR);
    makeTex(s.fl16, w / 16, h / 16, GL_RG16F, GL_NEAREST);
    makeTex(s.fl4, w / 4, h / 4, GL_RG16F, GL_LINEAR);

    // saída: CGLTexture dona do id, pra o Hyprland desenhar como se fosse a do cliente
    s.outT.id = 0; // o id antigo é apagado junto com o `out` antigo
    makeTex(s.outT, w, h, GL_RGBA8, GL_LINEAR);
    s.out = makeShared<Render::GL::CGLTexture>();
    s.out->m_texID = s.outT.id;
    s.out->m_size = {(double)w, (double)h};
    s.out->m_type = Render::TEXTURE_RGBA;
}

static void initGL() {
    G.init = true;
    G.copy2D = compile(FS_COPY_2D);
    G.copyExt = compile(FS_COPY_EXT, true);
    G.grade = compile(FS_GRADE);
    G.bright = compile(FS_BRIGHT);
    G.gauss = compile(FS_GAUSS);
    G.luma4 = compile(FS_LUMA4);
    G.luma16 = compile(FS_LUMA16);
    G.flow16 = compile(std::string(FS_COST) + FS_FLOW16);
    G.flow4 = compile(std::string(FS_COST) + FS_FLOW4);
    G.blur = compile(FS_BLUR);
    G.broken = !G.copy2D || !G.copyExt || !G.grade || !G.bright || !G.gauss || !G.luma4 || !G.luma16 || !G.flow16 || !G.flow4 || !G.blur;
    glGenVertexArrays(1, &G.vao);
}

static void bindTex(GLuint prog, const char* name, int unit, GLuint id, GLenum target = GL_TEXTURE_2D) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(target, id);
    glUniform1i(glGetUniformLocation(prog, name), unit);
}

static void pass(GLuint fb, int w, int h) {
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glViewport(0, 0, w, h);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void use(const SSurf& s, GLuint prog) {
    glUseProgram(prog);
    glUniform2f(glGetUniformLocation(prog, "px"), 1.f / s.w, 1.f / s.h);
    glUniform1f(glGetUniformLocation(prog, "minContrast"), MIN_CONTRAST);
}

static void process(SSurf& s, const SP<Render::ITexture>& src) {
    // salva o estado GL que o Hyprland espera encontrar
    GLint drawFb, readFb, prog, vao, active, vp[4], tex[4], texExt;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFb);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFb);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glGetIntegerv(GL_VIEWPORT, vp);
    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex[i]);
    }
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &texExt);
    const bool blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glBindVertexArray(G.vao);

    const int w = (int)src->m_size.x, h = (int)src->m_size.y;
    if (w != s.w || h != s.h)
        resize(s, w, h);

    if (!G.broken) {
        const bool ext = src->m_type == Render::TEXTURE_EXTERNAL;
        GLuint copy = ext ? G.copyExt : G.copy2D;
        use(s, copy);
        bindTex(copy, "src", 0, src->m_texID, ext ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D);
        // textura nova do cliente pode ainda estar com o min filter padrão (mipmap) -> amostra preto
        src->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        src->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        pass(g_post ? s.raw.fb : s.color.fb, s.w, s.h);
        if (ext) glBindTexture(GL_TEXTURE_EXTERNAL_OES, texExt);

        if (g_post) {
            use(s, G.grade);
            bindTex(G.grade, "src", 0, s.raw.id);
            glUniform1f(glGetUniformLocation(G.grade, "sharp"), SHARPNESS);
            glUniform1f(glGetUniformLocation(G.grade, "vib"), VIBRANCE);
            glUniform1f(glGetUniformLocation(G.grade, "con"), CONTRAST);
            pass(s.color.fb, s.w, s.h);

            use(s, G.bright);
            bindTex(G.bright, "color", 0, s.color.id);
            glUniform1f(glGetUniformLocation(G.bright, "thr"), BLOOM_THRESHOLD);
            pass(s.bl4a.fb, s.bl4a.w, s.bl4a.h);
            use(s, G.gauss);
            for (int i = 0; i < 2; i++) { // 2x H+V, passo de 1.5 texel de 1/4 -> raio ~50 px
                bindTex(G.gauss, "src", 0, s.bl4a.id);
                glUniform2f(glGetUniformLocation(G.gauss, "dir"), 1.5f / s.bl4a.w, 0.f);
                pass(s.bl4b.fb, s.bl4b.w, s.bl4b.h);
                bindTex(G.gauss, "src", 0, s.bl4b.id);
                glUniform2f(glGetUniformLocation(G.gauss, "dir"), 0.f, 1.5f / s.bl4a.h);
                pass(s.bl4a.fb, s.bl4a.w, s.bl4a.h);
            }
        }

        std::swap(s.cur4, s.prev4);
        std::swap(s.cur16, s.prev16);

        use(s, G.luma4);
        bindTex(G.luma4, "color", 0, s.color.id);
        pass(s.cur4.fb, s.cur4.w, s.cur4.h);

        use(s, G.luma16);
        bindTex(G.luma16, "cur4", 0, s.cur4.id);
        pass(s.cur16.fb, s.cur16.w, s.cur16.h);

        use(s, G.flow16);
        bindTex(G.flow16, "cur16", 0, s.cur16.id);
        bindTex(G.flow16, "prev16", 1, s.prev16.id);
        pass(s.fl16.fb, s.fl16.w, s.fl16.h);

        use(s, G.flow4);
        bindTex(G.flow4, "cur4", 0, s.cur4.id);
        bindTex(G.flow4, "prev4", 1, s.prev4.id);
        bindTex(G.flow4, "flow16", 2, s.fl16.id);
        pass(s.fl4.fb, s.fl4.w, s.fl4.h);

        use(s, G.blur);
        bindTex(G.blur, "color", 0, s.color.id);
        bindTex(G.blur, "flow4", 1, s.fl4.id);
        bindTex(G.blur, "bloom", 2, s.bl4a.id);
        glUniform1f(glGetUniformLocation(G.blur, "bloomI"), g_post ? BLOOM_INTENSITY : 0.f);
        glUniform1f(glGetUniformLocation(G.blur, "scale"), g_shutter * s.fps / TARGET_FPS);
        glUniform1f(glGetUniformLocation(G.blur, "maxBlurPx"), MAX_BLUR_PX);
        glUniform1f(glGetUniformLocation(G.blur, "hud"), g_hud ? 1.f : 0.f);
        pass(s.outT.fb, s.w, s.h);
    }

    for (int i = 0; i < 4; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, tex[i]);
    }
    glActiveTexture(active);
    glBindVertexArray(vao);
    glUseProgram(prog);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFb);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, readFb);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    if (blend) glEnable(GL_BLEND);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

// ---------------- hook ----------------

using drawSurface_t = void (*)(Render::IElementRenderer*, Render::CRenderContext&, WP<CSurfacePassElement>, const CRegion&);
static drawSurface_t g_orig = nullptr;

static void hkDrawSurface(Render::IElementRenderer* thisptr, Render::CRenderContext& ctx, WP<CSurfacePassElement> element, const CRegion& damage) {
    auto& d = element->m_data;
    if (!g_enabled || !d.mainSurface || d.popup || !d.pWindow || !d.texture || !d.surface || d.texture->m_type == Render::TEXTURE_INVALID ||
        !classMatches(d.pWindow->metadata().appID()))
        return g_orig(thisptr, ctx, element, damage);

    if (!G.init)
        initGL();
    if (G.broken)
        return g_orig(thisptr, ctx, element, damage);

    // limpa superfícies destruídas (aqui o contexto GL está ativo)
    std::erase_if(g_surfs, [](auto& kv) { return kv.second->surface.expired(); });

    auto& sp = g_surfs[d.surface.get()];
    if (!sp) {
        sp = std::make_unique<SSurf>();
        sp->surface = d.surface;
        SSurf* raw = sp.get();
        sp->commitListener = d.surface->m_events.commit.listen([raw] { raw->commits++; });
    }
    SSurf& s = *sp;

    // só recalcula com frame novo do cliente (ou mudança de tamanho); redesenho sem commit reusa o resultado
    if (s.processed != s.commits || (int)d.texture->m_size.x != s.w || (int)d.texture->m_size.y != s.h) {
        auto now = Time::steadyNow();
        float dt = std::chrono::duration<float>(now - s.lastFrame).count();
        s.lastFrame = now;
        if (dt > 0.f && dt < 0.25f)
            s.fps = s.fps * 0.9f + (1.f / dt) * 0.1f;
        process(s, d.texture);
        s.processed = s.commits;
        if (G.broken)
            return g_orig(thisptr, ctx, element, damage);
    }

    s.out->m_transform = d.texture->m_transform;
    s.out->m_imageDescription = d.texture->m_imageDescription;
    auto orig = d.texture;
    d.texture = s.out;
    g_orig(thisptr, ctx, element, damage);
    d.texture = orig;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    g_handle = handle;
    if (const char* c = getenv("MOTIONBLUR_CLASS"))
        setClass(c);

    auto pmf = &Render::IElementRenderer::drawSurface;
    void* addr;
    std::memcpy(&addr, &pmf, sizeof(addr));
    auto hook = HyprlandAPI::createFunctionHook(handle, addr, (void*)&hkDrawSurface);
    if (!hook || !hook->hook())
        throw std::runtime_error("[motionblur] falha ao hookar drawSurface");
    g_orig = (drawSurface_t)hook->m_original;

    // hl.plugin.motionblur.toggle() (dispatcher legado não é acessível pela config Lua)
    HyprlandAPI::addLuaFunction(handle, "motionblur", "toggle", [](lua_State*) {
        g_enabled = !g_enabled;
        return 0;
    });
    // hl.plugin.motionblur.class("org\\.vinegarhq\\.Sober|cs2"): regex que precisa bater com a class inteira
    HyprlandAPI::addLuaFunction(handle, "motionblur", "class", [](lua_State* L) {
        if (const char* c = lua_tostring(L, 1))
            setClass(c);
        return 0;
    });
    HyprlandAPI::addLuaFunction(handle, "motionblur", "strength", [](lua_State* L) {
        if (lua_isnumber(L, 1))
            g_shutter = (float)lua_tonumber(L, 1);
        return 0;
    });
    // hl.plugin.motionblur.hud(true|false), sem argumento alterna
    HyprlandAPI::addLuaFunction(handle, "motionblur", "hud", [](lua_State* L) {
        g_hud = lua_gettop(L) >= 1 ? lua_toboolean(L, 1) : !g_hud;
        return 0;
    });
    // hl.plugin.motionblur.post(true|false), sem argumento alterna
    HyprlandAPI::addLuaFunction(handle, "motionblur", "post", [](lua_State* L) {
        g_post = lua_gettop(L) >= 1 ? lua_toboolean(L, 1) : !g_post;
        return 0;
    });

    return {"motionblur", "Motion blur por fluxo óptico + cor, nitidez e bloom numa janela", "ls", "0.9"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_surfs.clear();
}
