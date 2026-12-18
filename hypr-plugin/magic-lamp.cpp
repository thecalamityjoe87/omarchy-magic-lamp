// Magic Lamp: Hyprland add-on that pours windows into the dock when they are
// minimized, and back out when they are restored. It is built, loaded and
// configured by the Magic Lamp Omarchy plugin (Service.qml + tools/load.sh).
//
// Omarchy minimizes by moving a window to the special workspace "minimized".
// Desktop::CGlobalWindowController::moveWindowToWorkspace is hooked:
//
//  - Into special:minimized from a visible workspace: a picture of the window
//    is taken just before the move (it is still on screen then), Hyprland's
//    own fade is cut short after it, and the picture pours into the dock.
//  - Out of special:minimized onto a visible workspace: the window is kept
//    unseen, its picture pours out of the dock to where it now is, and the
//    window shows again as the picture settles.
//
// The funnel: the picture is drawn as a strip of rows across the direction of
// the dock. Each row narrows toward the width of the window's place in the
// dock along a smooth S curve, and the rows nearest the dock slide down into
// it first, the far edge last, so the window bends and drains into the dock
// rather than shrinking as a box. Squeezed rows are shaded a little. The mesh
// is drawn with a shader into a framebuffer of the area the funnel can cover,
// and that goes into Hyprland's render pass as one texture, over everything.
//
// Where "the dock" is: any layer surface named omarchy-dock (Omarchy's dock and
// Hangar both use that name) on the window's monitor. Its input region is taken
// as the dock's card when it has one, and the window goes in near its far end,
// where minimized windows sit. With no dock, it goes to the middle of the
// bottom edge. The dock is never asked anything.
//
// A dock can say exactly where each window goes (see `spots` below):
//   hyprctl magiclamp spots <monitor> win:0xADDR=x,y,w,h icon:0xADDR=... next=...
//
// Configure:  hyprctl magiclamp set enabled=1 restore=1 duration=720
// Inspect:    hyprctl magiclamp
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/plugins/HookSystem.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/desktop/state/GlobalWindowController.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/protocols/LayerShell.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/pass/Pass.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>

#include <GLES3/gl32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Render;
using namespace Render::GL;

namespace {
    struct SConfig {
        bool enabled  = true;
        bool restore  = true;
        int  duration = 720; // ms, into the dock; out of it takes a little less
    };

    // Which screen edge the dock is on: the funnel drains toward it.
    enum eEdge : uint8_t {
        EDGE_BOTTOM = 0,
        EDGE_TOP,
        EDGE_LEFT,
        EDGE_RIGHT,
    };

    // One window on its way into or out of the dock.
    struct SFlight {
        PHLWINDOWREF     window;
        PHLMONITORREF    monitor;
        SP<IFramebuffer> picture; // the whole monitor, with the window drawn at `from`
        SP<IFramebuffer> canvas;  // where the funnel is drawn each frame
        CBox             from;    // the window with its decorations, global logical
        CBox             to;      // its place in the dock, global logical
        CBox             toFrom;  // where it was headed before the dock said otherwise
        Time::steady_tp  toSince; // when the dock said so
        bool             retargeted = false;
        CBox             area;    // all the funnel can cover, global logical
        eEdge            edge   = EDGE_BOTTOM;
        bool             inward = true;
        bool             mipped = false;
        Time::steady_tp  start;
        float            ms = 720.F;
    };

    using FMoveWindowToWorkspace = void (*)(const Desktop::CGlobalWindowController*, PHLWINDOW, PHLWORKSPACE);

    SConfig                    s_cfg;
    std::vector<SP<SFlight>>   s_flights;
    // Places a dock has reported, per monitor name: "win:<address>" a minimized
    // window's thumbnail, "icon:<address>" the icon of the app a window belongs
    // to, "next" where the next minimized window's thumbnail will go.
    std::map<std::string, std::map<std::string, CBox>> s_spots;
    constexpr float                                     RETARGET_MS = 200.F;
    CFunctionHook*             s_moveHook = nullptr;
    CHyprSignalListener        s_stage;
    SP<CEventLoopTimer>        s_tick;
    SP<IPC::Socket1::SCommand> s_cmd;
    int                        s_done = 0, s_skipped = 0, s_held = 0;
    bool                       s_glBroken = false;
    GLuint                     s_prog = 0, s_vao = 0, s_vbo = 0;
    float                      s_aniso = 0.F; // the GPU's most, 0 without the extension

    const std::string          MINIMIZED      = "special:minimized";
    const std::string          DOCK_NAMESPACE = "omarchy-dock";
    constexpr auto             TICK           = std::chrono::milliseconds(6);
    constexpr int              ROWS           = 96;
    constexpr int              COLS           = 12;

    // ---- curves --------------------------------------------------------------

    float clamp01(float t) {
        return std::clamp(t, 0.F, 1.F);
    }

    float smooth(float t) {
        t = clamp01(t);
        return t * t * (3.F - 2.F * t);
    }

    // Gentle at both ends and never rushed in the middle: each row adds its
    // own easing on top of this.
    float easeInOut(float t) {
        return 0.5F - 0.5F * std::cos(3.14159265F * clamp01(t));
    }

    float lerp(float a, float b, float t) {
        return a + (b - a) * t;
    }

    // 0 at the window, 1 in the dock, from the time since the start.
    float progress(const SFlight& f, const Time::steady_tp& now) {
        const float T = clamp01(std::chrono::duration<float, std::milli>(now - f.start).count() / f.ms);
        // Into the dock it gathers speed as it drains; out of it, it slows as
        // it settles in place.
        return f.inward ? easeInOut(T) : 1.F - easeInOut(T);
    }

    bool finished(const SFlight& f, const Time::steady_tp& now) {
        return std::chrono::duration<float, std::milli>(now - f.start).count() >= f.ms;
    }

    // See-through on the last stretch into the dock, so the dock's own
    // thumbnail or icon takes over without a jump.
    float alphaAt(float p) {
        return clamp01((1.F - p) / 0.18F);
    }

    // ---- the funnel ------------------------------------------------------------
    //
    // Worked out in the dock's frame: `u` runs along the dock, `w` grows toward
    // it. Rows are lines of constant w.

    Vector2D toLocal(eEdge e, const Vector2D& g) {
        switch (e) {
            case EDGE_TOP: return {g.x, -g.y};
            case EDGE_LEFT: return {g.y, -g.x};
            case EDGE_RIGHT: return {g.y, g.x};
            default: return g;
        }
    }

    Vector2D toGlobal(eEdge e, const Vector2D& l) {
        switch (e) {
            case EDGE_TOP: return {l.x, -l.y};
            case EDGE_LEFT: return {-l.y, l.x};
            case EDGE_RIGHT: return {l.y, l.x};
            default: return l;
        }
    }

    struct SSpan {
        float u0, u1, w0, w1; // w0 far from the dock, w1 nearest it
    };

    SSpan localSpan(eEdge e, const CBox& b) {
        const auto A = toLocal(e, {b.x, b.y}), B = toLocal(e, {b.x + b.width, b.y + b.height});
        return {(float)std::min(A.x, B.x), (float)std::max(A.x, B.x), (float)std::min(A.y, B.y), (float)std::max(A.y, B.y)};
    }

    struct SVertex {
        Vector2D pos;   // global logical
        Vector2D src;   // where this point of the window was, global logical
        float    shade; // 1 untouched, less where squeezed
        Vector2D edge;  // across and along the window, 0 to 1, for smooth edges
    };

    // A grid of (ROWS + 1) x (COLS + 1) points, row by row, far edge first:
    // fine enough that the picture bends smoothly rather than in facets.
    void funnel(const SFlight& f, const CBox& to, float p, std::vector<SVertex>& out) {
        out.clear();
        const SSpan W = localSpan(f.edge, f.from), T = localSpan(f.edge, to);
        // The funnel's mouth is the window's far edge, its neck the dock's
        // place; how far down the funnel a row is decides how narrow it is.
        const float MOUTH = W.w0, NECK = std::max(T.w0, W.w0 + 1.F);
        // The sides start bending before anything moves.
        const float BEND = smooth(p / 0.45F);

        for (int i = 0; i <= ROWS; i++) {
            const float V = (float)i / ROWS; // 0 far edge, 1 nearest the dock
            // Rows nearest the dock go first; the far edge leaves last and
            // arrives as p reaches 1.
            const float LAG   = (1.F - V) * 0.25F;
            const float SLIDE = smooth((p - 0.1F - LAG) / (1.F - 0.1F - 0.25F));
            const float WO    = lerp(W.w0, W.w1, V);
            const float WN    = lerp(WO, lerp(T.w0, T.w1, V), SLIDE);
            // How far down the funnel this row now is: 0 at the mouth, 1 in the neck.
            const float DEPTH = smooth((WN - MOUTH) / (NECK - MOUTH));
            const float NARROW = std::max(DEPTH * BEND, SLIDE);
            const float U0 = lerp(W.u0, T.u0, NARROW), U1 = lerp(W.u1, T.u1, NARROW);
            const float SHADE = 1.F - 0.16F * std::sin(3.14159265F * NARROW) * (1.F - SLIDE * SLIDE);

            for (int j = 0; j <= COLS; j++) {
                const float C = (float)j / COLS;
                out.push_back({toGlobal(f.edge, {lerp(U0, U1, C), WN}), toGlobal(f.edge, {lerp(W.u0, W.u1, C), WO}), SHADE, {C, V}});
            }
        }
    }

    // ---- GL ------------------------------------------------------------------

    const char* VERT = R"(#version 300 es
precision highp float;
layout(location = 0) in vec2 pos;
layout(location = 1) in vec2 uv;
layout(location = 2) in float shade;
layout(location = 3) in vec2 edge;
out vec2 vUv;
out float vShade;
out vec2 vEdge;
void main() {
    vUv = uv;
    vShade = shade;
    vEdge = edge;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)";

    const char* FRAG = R"(#version 300 es
precision highp float;
in vec2 vUv;
in float vShade;
in vec2 vEdge;
uniform sampler2D tex;
out vec4 fragColor;
void main() {
    // How much of this pixel the picture covers at its outline: the bent
    // sides are smooth instead of stepped.
    vec2 d = min(vEdge, 1.0 - vEdge) / max(fwidth(vEdge), vec2(1e-5));
    float cover = clamp(min(d.x, d.y) + 0.5, 0.0, 1.0);
    vec4 c = texture(tex, vUv);
    fragColor = vec4(c.rgb * vShade, c.a) * cover;
}
)";

    GLuint compile(GLenum type, const char* src) {
        const GLuint S = glCreateShader(type);
        glShaderSource(S, 1, &src, nullptr);
        glCompileShader(S);
        GLint ok = 0;
        glGetShaderiv(S, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glDeleteShader(S);
            return 0;
        }
        return S;
    }

    bool initGL() {
        if (s_glBroken)
            return false;
        if (s_prog)
            return true;
        const GLuint V = compile(GL_VERTEX_SHADER, VERT), F = compile(GL_FRAGMENT_SHADER, FRAG);
        if (V && F) {
            s_prog = glCreateProgram();
            glAttachShader(s_prog, V);
            glAttachShader(s_prog, F);
            glLinkProgram(s_prog);
            GLint ok = 0;
            glGetProgramiv(s_prog, GL_LINK_STATUS, &ok);
            if (!ok) {
                glDeleteProgram(s_prog);
                s_prog = 0;
            }
        }
        if (V)
            glDeleteShader(V);
        if (F)
            glDeleteShader(F);
        if (!s_prog) {
            s_glBroken = true;
            return false;
        }
        glGenVertexArrays(1, &s_vao);
        glGenBuffers(1, &s_vbo);
        // Rows squeezed far more one way than the other blur or block up with
        // plain mipmaps; anisotropic filtering keeps them sharp.
        GLint exts = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &exts);
        for (GLint i = 0; i < exts; i++) {
            const auto* E = (const char*)glGetStringi(GL_EXTENSIONS, i);
            if (E && std::string(E) == "GL_EXT_texture_filter_anisotropic") {
                glGetFloatv(0x84FF /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */, &s_aniso);
                break;
            }
        }
        return true;
    }

    void freeGL() {
        if (g_pHyprOpenGL)
            g_pHyprOpenGL->makeEGLCurrent();
        if (s_prog)
            glDeleteProgram(s_prog);
        if (s_vbo)
            glDeleteBuffers(1, &s_vbo);
        if (s_vao)
            glDeleteVertexArrays(1, &s_vao);
        s_prog = s_vao = s_vbo = 0;
    }

    // Hyprland mirrors part of the GL state on its side. That part goes through
    // its own setters; the rest is put back as it was.
    struct SGLState {
        GLint program = 0, vao = 0, vbo = 0, tex0 = 0;
        bool  blend = false, scissor = false;

        SGLState() {
            glGetIntegerv(GL_CURRENT_PROGRAM, &program);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &vbo);
            g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex0);
            blend   = g_pHyprOpenGL->blendEnabled();
            scissor = glIsEnabled(GL_SCISSOR_TEST);
            g_pHyprOpenGL->blend(false);
            g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, false);
        }
        ~SGLState() {
            g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex0);
            glBindVertexArray(vao);
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            glUseProgram(program);
            g_pHyprOpenGL->blend(blend);
            g_pHyprOpenGL->setCapStatus(GL_SCISSOR_TEST, scissor);
        }
    };

    // ---- the pass element ------------------------------------------------------

    class CFunnelElement : public IPassElement {
      public:
        CFunnelElement(SP<SFlight> f, float p, const CBox& to) : m_flight(std::move(f)), m_p(p), m_to(to) {}

        std::vector<UP<IPassElement>> draw(CRenderContext& ctx) override {
            std::vector<UP<IPassElement>> out;
            const auto                    MON = m_flight->monitor.lock();
            auto&                         F   = *m_flight;
            if (!MON || !F.picture || !F.picture->getTexture())
                return out;

            const float SCALE = MON->m_scale;
            // The canvas covers the whole area the funnel can reach, in px.
            const CBox  AREA = F.area.copy().translate(-MON->m_position).scale(SCALE).round();
            if (AREA.width < 1 || AREA.height < 1 || AREA.width > 16384 || AREA.height > 16384)
                return out;

            {
                SGLState state;
                if (!initGL())
                    return out;
                if (!F.canvas)
                    F.canvas = g_pHyprRenderer->createFB("magic lamp funnel");
                if ((!F.canvas->isAllocated() || F.canvas->m_size != AREA.size()) && !F.canvas->alloc(AREA.width, AREA.height, DRM_FORMAT_ABGR8888))
                    return out;

                const auto TEX = F.picture->getTexture();
                TEX->bind();
                if (!F.mipped) {
                    // Drawn ever smaller; filtered down in steps it doesn't shimmer.
                    glGenerateMipmap(GL_TEXTURE_2D);
                    F.mipped = true;
                }
                TEX->setTexParameter(GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                TEX->setTexParameter(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                if (s_aniso > 1.F)
                    glTexParameterf(GL_TEXTURE_2D, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */, std::min(s_aniso, 16.F));
                TEX->setTexParameter(GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                TEX->setTexParameter(GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

                std::vector<SVertex> mesh;
                funnel(F, m_to, m_p, mesh);
                // Two triangles per grid cell.
                std::vector<float> data;
                data.reserve(ROWS * COLS * 6 * 7);
                const Vector2D MONSIZE = MON->m_size;
                const auto     PUSH    = [&](const SVertex& v) {
                    const Vector2D PX = (v.pos - MON->m_position) * SCALE;
                    data.push_back((PX.x - AREA.x) / AREA.width * 2.F - 1.F);
                    data.push_back((PX.y - AREA.y) / AREA.height * 2.F - 1.F);
                    data.push_back((v.src.x - MON->m_position.x) / MONSIZE.x);
                    data.push_back((v.src.y - MON->m_position.y) / MONSIZE.y);
                    data.push_back(v.shade);
                    data.push_back(v.edge.x);
                    data.push_back(v.edge.y);
                };
                for (int r = 0; r < ROWS; r++) {
                    for (int c = 0; c < COLS; c++) {
                        const auto& A = mesh[r * (COLS + 1) + c];
                        const auto& B = mesh[r * (COLS + 1) + c + 1];
                        const auto& C = mesh[(r + 1) * (COLS + 1) + c];
                        const auto& D = mesh[(r + 1) * (COLS + 1) + c + 1];
                        PUSH(A), PUSH(B), PUSH(C), PUSH(B), PUSH(D), PUSH(C);
                    }
                }

                auto scope = g_pHyprRenderer->bindTempFB(ctx, F.canvas);
                g_pHyprOpenGL->setViewport(0, 0, AREA.width, AREA.height);
                glClearColor(0, 0, 0, 0);
                glClear(GL_COLOR_BUFFER_BIT);

                glUseProgram(s_prog);
                glUniform1i(glGetUniformLocation(s_prog, "tex"), 0);
                glBindVertexArray(s_vao);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
                glBufferData(GL_ARRAY_BUFFER, data.size() * sizeof(float), data.data(), GL_STREAM_DRAW);
                for (GLuint a = 0; a < 4; a++)
                    glEnableVertexAttribArray(a);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 7 * sizeof(float), (void*)0);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 7 * sizeof(float), (void*)(2 * sizeof(float)));
                glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, 7 * sizeof(float), (void*)(4 * sizeof(float)));
                glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, 7 * sizeof(float), (void*)(5 * sizeof(float)));
                g_pHyprOpenGL->setActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, TEX->m_texID);
                glDrawArrays(GL_TRIANGLES, 0, data.size() / 7);
                for (GLuint a = 0; a < 4; a++)
                    glDisableVertexAttribArray(a);
            }

            // Same colors as the picture it was drawn from.
            F.canvas->setImageDescription(F.picture->imageDescription());

            CTexPassElement::SRenderData data;
            data.tex    = F.canvas->getTexture();
            data.box    = AREA;
            data.a      = alphaAt(m_p);
            data.damage = CRegion{AREA};
            out.emplace_back(makeUnique<CTexPassElement>(std::move(data)));
            return out;
        }

        bool needsLiveBlur(CRenderContext&) override {
            return false;
        }
        bool needsPrecomputeBlur(CRenderContext&) override {
            return false;
        }
        const char* passName() override {
            return "CFunnelElement";
        }
        ePassElementType type() override {
            return EK_CUSTOM;
        }
        std::optional<CBox> boundingBox(CRenderContext&) override {
            const auto MON = m_flight->monitor.lock();
            if (!MON)
                return std::nullopt;
            return m_flight->area.copy().translate(-MON->m_position);
        }
        bool disableSimplification(CRenderContext&) override {
            return true;
        }

      private:
        SP<SFlight> m_flight;
        float       m_p = 0.F;
        CBox        m_to;
    };

    // ---- the dock ------------------------------------------------------------

    struct SDock {
        CBox  card; // global logical
        eEdge edge = EDGE_BOTTOM;
    };

    std::optional<SDock> dockOn(const PHLMONITOR& mon) {
        for (const auto& layer : mon->m_layerSurfaceLayers) {
            for (const auto& ref : layer) {
                const auto LS = ref.lock();
                if (!LS || !LS->mapped() || LS->m_namespace != DOCK_NAMESPACE || LS->m_geometry.width < 1 || LS->m_geometry.height < 1)
                    continue;

                SDock      dock;
                const bool VERTICAL = LS->m_geometry.height > LS->m_geometry.width;
                dock.card           = LS->m_geometry;
                dock.edge           = VERTICAL ? EDGE_RIGHT : EDGE_BOTTOM;

                const auto RES = LS->m_layerSurface.lock();
                if (RES) {
                    const uint32_t A = RES->m_current.anchor;
                    // zwlr_layer_surface_v1 anchors: top 1, bottom 2, left 4, right 8.
                    if (VERTICAL && (A & 4) && !(A & 8))
                        dock.edge = EDGE_LEFT;
                    else if (!VERTICAL && (A & 1) && !(A & 2))
                        dock.edge = EDGE_TOP;
                    const auto SURF = RES->m_surface.lock();
                    if (SURF) {
                        // Only the card takes input; that box is the card.
                        CRegion    input = SURF->m_current.input.copy().intersect(CBox{0, 0, LS->m_geometry.width, LS->m_geometry.height});
                        const auto EXT   = input.getExtents();
                        if (!input.empty() && EXT.width >= 8 && EXT.height >= 8)
                            dock.card = EXT.copy().translate(LS->m_geometry.pos());
                    }
                }
                return dock;
            }
        }
        return std::nullopt;
    }

    std::string addressOf(const PHLWINDOW& w) {
        return std::format("0x{:x}", (uintptr_t)w.get());
    }

    // The window's shape, as large as fits in `box`, centered in it.
    CBox fitted(const CBox& box, const CBox& window) {
        const double ASPECT = window.height > 0 ? window.width / window.height : 1.5;
        const double W = std::min(box.width, box.height * ASPECT), H = W / ASPECT;
        return CBox{box.x + (box.width - W) / 2.0, box.y + (box.height - H) / 2.0, W, H};
    }

    // Where the dock says this window goes: its thumbnail, else (going in) the
    // place the next thumbnail takes, else its app's icon.
    std::optional<CBox> reportedSpot(const PHLMONITOR& mon, const PHLWINDOW& w, bool inward) {
        const auto IT = s_spots.find(mon->m_name);
        if (IT == s_spots.end())
            return std::nullopt;
        const auto& SPOTS = IT->second;
        const auto  ADDR  = addressOf(w);
        for (const auto& key : {"win:" + ADDR, std::string(inward ? "next" : ""), "icon:" + ADDR}) {
            if (key.empty())
                continue;
            if (const auto S = SPOTS.find(key); S != SPOTS.end())
                return S->second;
        }
        return std::nullopt;
    }

    // The window's place in the dock: where the dock says, or else near the
    // far end of the card, where minimized windows usually wait; as a
    // thumbnail of the window's shape.
    std::pair<CBox, eEdge> slotFor(const PHLMONITOR& mon, const CBox& window, const PHLWINDOW& w, bool inward) {
        const auto  DOCK   = dockOn(mon);
        const float ASPECT = window.height > 0 ? window.width / window.height : 1.5F;
        if (const auto SPOT = reportedSpot(mon, w, inward))
            return {fitted(*SPOT, window), DOCK ? DOCK->edge : EDGE_BOTTOM};

        CBox        card;
        eEdge       edge = EDGE_BOTTOM;
        if (DOCK) {
            card = DOCK->card;
            edge = DOCK->edge;
        } else {
            // No dock: the middle of the bottom edge.
            const float S = 56.F;
            card          = CBox{mon->m_position.x + mon->m_size.x / 2.F - S / 2.F, mon->m_position.y + mon->m_size.y - S, S, S};
        }

        const bool  VERTICAL = edge == EDGE_LEFT || edge == EDGE_RIGHT;
        const float CROSS    = std::max(16.F, (float)std::min(VERTICAL ? card.width : card.height, 96.0));
        const float SIDE     = CROSS * 0.62F;
        const float W        = ASPECT >= 1 ? SIDE : SIDE * ASPECT;
        const float H        = ASPECT >= 1 ? SIDE / ASPECT : SIDE;

        float       cx, cy;
        if (!DOCK) {
            cx = card.x + card.width / 2.F;
            cy = card.y + card.height / 2.F;
        } else if (VERTICAL) {
            cx = card.x + card.width / 2.F;
            cy = std::max<float>(card.y + CROSS / 2.F, card.y + card.height - CROSS * 1.5F);
        } else {
            cy = card.y + card.height / 2.F;
            cx = std::max<float>(card.x + CROSS / 2.F, card.x + card.width - CROSS * 1.5F);
        }

        // A dock that has slid away is still there, just off the screen; the
        // window goes to the edge it slid behind.
        const float L = mon->m_position.x + W / 2.F, R = mon->m_position.x + mon->m_size.x - W / 2.F;
        const float T = mon->m_position.y + H / 2.F, B = mon->m_position.y + mon->m_size.y - H / 2.F;
        cx            = std::clamp(cx, L, std::max(L, R));
        cy            = std::clamp(cy, T, std::max(T, B));
        return {CBox{cx - W / 2.F, cy - H / 2.F, W, H}, edge};
    }

    // ---- driving it ------------------------------------------------------------

    void damage(const CBox& b) {
        if (b.width > 0 && b.height > 0)
            g_pHyprRenderer->damageBox(b.copy().expand(4));
    }

    void showWindow(const PHLWINDOW& w) {
        if (!w)
            return;
        if (auto& a = w->presentation().alpha(Desktop::View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE); a)
            a->setValueAndWarp(1.F);
        g_pHyprRenderer->damageWindow(w);
    }

    void land(const SP<SFlight>& f) {
        damage(f->area);
        if (!f->inward)
            showWindow(f->window.lock());
        s_done++;
    }

    CBox mix(const CBox& a, const CBox& b, float t) {
        return CBox{lerp(a.x, b.x, t), lerp(a.y, b.y, t), lerp(a.width, b.width, t), lerp(a.height, b.height, t)};
    }

    // Where the window is headed now: a change of target eases in.
    CBox targetNow(const SFlight& f, const Time::steady_tp& now) {
        if (!f.retargeted)
            return f.to;
        return mix(f.toFrom, f.to, smooth(std::chrono::duration<float, std::milli>(now - f.toSince).count() / RETARGET_MS));
    }

    CBox unite(const CBox& a, const CBox& b);

    void areaFor(SFlight& f) {
        const auto MON    = f.monitor.lock();
        const CBox SCREEN = MON ? CBox{MON->m_position, MON->m_size} : CBox{};
        CBox       all    = unite(f.from, f.to);
        if (f.retargeted)
            all = unite(all, f.toFrom);
        f.area = all.intersection(SCREEN).expand(2).intersection(SCREEN);
    }

    // A window minimized before the dock had its thumbnail: once the dock
    // reports the thumbnail's place, head there instead.
    void retarget(SFlight& f, const Time::steady_tp& now) {
        const auto MON = f.monitor.lock();
        const auto W   = f.window.lock();
        if (!MON || !W || !f.inward)
            return;
        const auto SPOT = reportedSpot(MON, W, true);
        if (!SPOT)
            return;
        const CBox TO = fitted(*SPOT, f.from);
        if (std::abs(TO.x - f.to.x) < 1 && std::abs(TO.y - f.to.y) < 1 && std::abs(TO.width - f.to.width) < 1)
            return;
        damage(f.area);
        f.toFrom     = targetNow(f, now);
        f.to         = TO;
        f.toSince    = now;
        f.retargeted = true;
        areaFor(f);
    }

    void tick() {
        const auto NOW = Time::steadyNow();
        for (const auto& f : s_flights)
            retarget(*f, NOW);
        for (auto it = s_flights.begin(); it != s_flights.end();) {
            if (finished(**it, NOW) || !(*it)->monitor.lock()) {
                land(*it);
                it = s_flights.erase(it);
            } else {
                damage((*it)->area);
                ++it;
            }
        }
        if (!s_flights.empty())
            s_tick->updateTimeout(TICK);
    }

    void onStage(const Event::SRenderStageEvent& ev) {
        if (ev.stage != RENDER_LAST_MOMENT || !ev.context || s_flights.empty() || s_glBroken)
            return;
        const auto NOW = Time::steadyNow();
        for (const auto& f : s_flights) {
            const auto MON = f->monitor.lock();
            if (!MON || MON != ev.monitor)
                continue;
            // A window coming back is shown on the next tick, not this frame:
            // until then its picture stays in place, or a frame would go out
            // with neither (a blink as big as the window).
            if (finished(*f, NOW)) {
                if (f->inward)
                    continue;
                s_held++;
                IHyprRenderer::addPassElement(ev.context->get(), makeUnique<CFunnelElement>(f, 0.F, targetNow(*f, NOW)));
                continue;
            }
            IHyprRenderer::addPassElement(ev.context->get(), makeUnique<CFunnelElement>(f, progress(*f, NOW), targetNow(*f, NOW)));
        }
    }

    CBox unite(const CBox& a, const CBox& b) {
        const double X1 = std::min(a.x, b.x), Y1 = std::min(a.y, b.y);
        const double X2 = std::max(a.x + a.width, b.x + b.width), Y2 = std::max(a.y + a.height, b.y + b.height);
        return CBox{X1, Y1, X2 - X1, Y2 - Y1};
    }

    void startFlight(const PHLWINDOW& w, SP<IFramebuffer> picture, const CBox& at, bool inward) {
        const auto MON = w->m_monitor.lock();
        if (!MON || !picture || at.width < 2 || at.height < 2 || s_glBroken) {
            s_skipped++;
            if (!inward)
                showWindow(w);
            return;
        }
        std::erase_if(s_flights, [&](const SP<SFlight>& f) {
            if (f->window.lock() != w)
                return false;
            damage(f->area);
            return true;
        });

        const auto [slot, edge] = slotFor(MON, at, w, inward);
        auto f                  = makeShared<SFlight>();
        f->window               = w;
        f->monitor              = MON;
        f->picture              = picture;
        f->from                 = at;
        f->to                   = slot;
        f->edge   = edge;
        // Only the monitor's own area is drawn.
        areaFor(*f);
        f->inward = inward;
        f->start  = Time::steadyNow();
        f->ms     = inward ? s_cfg.duration : s_cfg.duration * 0.85F;
        damage(f->area);
        s_flights.emplace_back(std::move(f));
        s_tick->updateTimeout(TICK);
    }

    bool animationsOn() {
        static auto PANIM = CConfigValue<Config::INTEGER>("animations:enabled");
        return *PANIM != 0;
    }

    bool isMinimized(const PHLWORKSPACE& ws) {
        return ws && (ws->displayName() == MINIMIZED || ws->addressableName() == MINIMIZED);
    }

    // Desktop::CGlobalWindowController::moveWindowToWorkspace: the whole move,
    // with the window placed on its new workspace and Hyprland's fades set up
    // by the time the original returns.
    void hkMoveWindowToWorkspace(const Desktop::CGlobalWindowController* self, PHLWINDOW w, PHLWORKSPACE ws) {
        const auto ORIGINAL = (FMoveWindowToWorkspace)s_moveHook->m_original;
        const auto OLD      = w ? w->m_workspace : nullptr;

        const bool ON      = s_cfg.enabled && !s_glBroken && animationsOn() && w && OLD && ws && OLD != ws && w->mapped();
        const bool INWARD  = ON && isMinimized(ws) && !isMinimized(OLD) && OLD->visible();
        const bool OUTWARD = ON && s_cfg.restore && isMinimized(OLD) && !isMinimized(ws);

        SP<IFramebuffer> picture;
        CBox             at;
        if (INWARD) {
            at      = w->getFullWindowBoundingBox();
            picture = g_pHyprRenderer->makeSnapshotFB(w);
        }

        ORIGINAL(self, w, ws);

        if (INWARD) {
            if (picture) {
                // Hyprland's own fade would draw under the funnel; end it now.
                if (auto& a = w->presentation().alpha(Desktop::View::WINDOW_ALPHA_MOVE_TO_WORKSPACE); a)
                    a->setValueAndWarp(0.F);
                g_pHyprRenderer->damageWindow(w);
            }
            startFlight(w, picture, at, true);
        } else if (OUTWARD && w->m_workspace == ws && ws->visible()) {
            // Hyprland has just started fading it in from nothing; the picture
            // is taken whole, and the window waits unseen for the funnel.
            auto& fadeIn = w->presentation().alpha(Desktop::View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE);
            if (fadeIn)
                fadeIn->setValueAndWarp(1.F);
            at      = w->getFullWindowBoundingBox();
            picture = g_pHyprRenderer->makeSnapshotFB(w);
            if (fadeIn)
                fadeIn->setValueAndWarp(picture ? 0.F : 1.F);
            g_pHyprRenderer->damageWindow(w);
            startFlight(w, picture, at, false);
        }
    }

    // ---- hyprctl ---------------------------------------------------------------

    int number(const std::string& v, int lo, int hi, int fallback) {
        try {
            return std::clamp(std::stoi(v), lo, hi);
        } catch (...) { return fallback; }
    }

    IPC::Socket1::SResponse command(const IPC::Socket1::SRequest& req) {
        std::istringstream in(req.command);
        std::string        word, sub;
        in >> word >> sub;
        if (sub == "spots") {
            // spots <monitor> key=x,y,w,h ... : all of that monitor's places at
            // once, global logical coordinates.
            std::string monitor;
            in >> monitor;
            if (monitor.empty() || monitor.size() > 64)
                return IPC::Socket1::SResponse(std::string("usage: spots <monitor> key=x,y,w,h ..."));
            std::map<std::string, CBox> spots;
            for (std::string kv; in >> kv && spots.size() < 512;) {
                const auto EQ = kv.find('=');
                if (EQ == std::string::npos || EQ == 0 || EQ > 80)
                    continue;
                double            v[4] = {0, 0, 0, 0};
                std::stringstream nums(kv.substr(EQ + 1));
                char              comma = 0;
                if (!(nums >> v[0] >> comma >> v[1] >> comma >> v[2] >> comma >> v[3]) || !std::isfinite(v[0]) || !std::isfinite(v[1]) || v[2] < 1 || v[3] < 1 ||
                    v[2] > 4096 || v[3] > 4096 || std::abs(v[0]) > 1e6 || std::abs(v[1]) > 1e6)
                    continue;
                spots[kv.substr(0, EQ)] = CBox{v[0], v[1], v[2], v[3]};
            }
            if (spots.empty())
                s_spots.erase(monitor);
            else
                s_spots[monitor] = std::move(spots);
            if (s_spots.size() > 16)
                s_spots.erase(s_spots.begin());
            return IPC::Socket1::SResponse(std::string("ok"));
        }
        if (sub == "set") {
            for (std::string kv; in >> kv;) {
                const auto EQ = kv.find('=');
                if (EQ == std::string::npos)
                    continue;
                const auto K = kv.substr(0, EQ), V = kv.substr(EQ + 1);
                if (K == "enabled")
                    s_cfg.enabled = V == "1" || V == "true";
                else if (K == "restore")
                    s_cfg.restore = V == "1" || V == "true";
                else if (K == "duration")
                    s_cfg.duration = number(V, 120, 1200, s_cfg.duration);
            }
            return IPC::Socket1::SResponse(std::string("ok"));
        }
        return IPC::Socket1::SResponse(std::format("enabled={} restore={} duration={} flying={} done={} skipped={} held={} gl={} aniso={}\n", s_cfg.enabled ? 1 : 0,
                                                    s_cfg.restore ? 1 : 0, s_cfg.duration, s_flights.size(), s_done, s_skipped, s_held, s_glBroken ? "broken" : "ok", s_aniso) +
                                        [] {
                                            std::string out;
                                            for (const auto& [mon, spots] : s_spots) {
                                                out += std::format("spots on {}: {}\n", mon, spots.size());
                                                for (const auto& [k, b] : spots)
                                                    out += std::format("  {} {:.0f},{:.0f} {:.0f}x{:.0f}\n", k, b.x, b.y, b.width, b.height);
                                            }
                                            return out;
                                        }());
    }
}

#ifndef MAGIC_LAMP_BUILD
#define MAGIC_LAMP_BUILD "dev"
#endif

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("magic-lamp: built for a different Hyprland version; rebuild it");
    if (g_pHyprRenderer->type() != IHyprRenderer::RT_GL)
        throw std::runtime_error("magic-lamp: needs Hyprland's OpenGL renderer");

    for (const auto& fn : HyprlandAPI::findFunctionsByName(handle, "moveWindowToWorkspace")) {
        if (!fn.demangled.contains("Desktop::CGlobalWindowController::moveWindowToWorkspace"))
            continue;
        s_moveHook = HyprlandAPI::createFunctionHook(handle, fn.address, (void*)&hkMoveWindowToWorkspace);
        break;
    }
    if (!s_moveHook)
        throw std::runtime_error("magic-lamp: moveWindowToWorkspace not found in Hyprland");
    if (!s_moveHook->hook())
        throw std::runtime_error("magic-lamp: could not hook moveWindowToWorkspace");

    s_tick = makeShared<CEventLoopTimer>(std::nullopt, [](SP<CEventLoopTimer>, void*) { tick(); }, nullptr);
    g_pEventLoopManager->addTimer(s_tick);

    s_stage = Event::bus()->m_events.render.stage.listen([](const Event::SRenderStageEvent& ev) { onStage(ev); });
    s_cmd   = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{.name = "magiclamp", .match = IPC::Socket1::COMMAND_MATCH_PREFIX, .handler = command});

    return {"magic-lamp", "Windows pour into the dock when minimized, and back out", "thecalamityjoe87", "0.1.1+" MAGIC_LAMP_BUILD};
}

APICALL EXPORT void PLUGIN_EXIT() {
    s_stage.reset();
    for (const auto& f : s_flights) {
        damage(f->area);
        if (!f->inward)
            showWindow(f->window.lock());
    }
    // The pass may keep the last frame's elements; none may outlive this code.
    g_pHyprRenderer->context().m_pass.removeAllOfType("CFunnelElement");
    s_flights.clear();
    if (s_tick) {
        s_tick->cancel();
        g_pEventLoopManager->removeTimer(s_tick);
        s_tick.reset();
    }
    freeGL();
    s_moveHook = nullptr; // Hyprland removes a plugin's hooks when it unloads
}
