/*
 * pc_previewer/src/main.c
 *
 * Project Bifrost — Fast-Iteration 400x240 PC OpenGL 1.1 Previewer
 * Zero external dependencies: Win32/WGL on Windows (MinGW), X11/GLX on Linux/WSL.
 *
 * Runs the exact portable common/ pipeline end-to-end at 60 FPS:
 *   VRAM_A (256x192 RGB555)
 *     -> optional 3DS LGYFB1 8x8 Morton Z-order RGBA8 simulation
 *     -> bifrost_decode_morton_rgba8_frame() / bifrost_decode_vram_frame()
 *     -> bifrost_gx_execute()
 *     -> 400x240 (15:9) / 320x240 (4:3) OpenGL render
 */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <GL/glx.h>
#include <time.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "bifrost_protocol.h"
#include "bifrost_gxfifo.h"
#include "bifrost_texture.h"
#include "bifrost_dl_cache.h"
#include "bifrost_demo_scene.h"
#include "bifrost_gl_renderer.h"
#include "vram_source.h"

#define BIFROST_HOLD_FRAMES   6u
#define BIFROST_MAX_RX_BYTES  BIFROST_MAX_FRAME_BYTES
#define BIFROST_TARGET_FPS    60.0

typedef struct {
    BifrostDemoSceneId scene_id;
    float              angle_deg;
    BifrostAspectMode  aspect;
    bool               aspect_user_override;
    int                scale;
    bool               use_morton;
    bool               wireframe;
    bool               show_raw_vram;
    bool               enable_textures;
    bool               linear_filter;
    bool               paused;
    bool               quit;
    bool               save_shot_req;
    int                win_w;
    int                win_h;
    int                max_frames;
    const char        *vram_file;
    uint16_t           tcp_port;
    const char        *dump_ppm;
} AppConfig;

typedef struct {
    BifrostVramSource src;
    BifrostGlRenderer gl;
    BifrostGxState    gx;
    BifrostTexMemory  tex_mem;
    BifrostDlCache    dl_cache;
    uint16_t          vram_a[BIFROST_VRAM_PIXELS];
    uint32_t          morton_rgba8[BIFROST_VRAM_PIXELS];
    uint8_t           rx_scratch[BIFROST_MAX_RX_BYTES];
    uint8_t           rx_last_good[BIFROST_MAX_RX_BYTES];
    BifrostTriVertex  tris[BIFROST_PC_MAX_VERTS];
    BifrostDrawBatch  batches[BIFROST_PC_MAX_BATCHES];
    size_t            nverts;
    size_t            nbatches;
    BifrostStatus     last_status;
    BifrostPacketHeader last_hdr;
    uint32_t          last_good_len;
    uint16_t          last_good_flags;
    uint32_t          hold_frames;
    uint32_t          frame_count;
    uint32_t          fps_frames;
    double            fps_timer_sec;
    double            measured_fps;
} AppState;

static AppState s_app;
static AppConfig s_cfg;

#ifdef _WIN32
static HWND  s_hwnd  = NULL;
static HDC   s_hdc   = NULL;
static HGLRC s_hglrc = NULL;
static LARGE_INTEGER s_qpc_freq;
#else
static Display   *s_dpy = NULL;
static Window     s_win = 0;
static GLXContext s_glx = NULL;
static Atom       s_wm_delete = 0;
#endif

static const char *aspect_label(BifrostAspectMode a) {
    switch (a) {
        case BIFROST_ASPECT_WIDESCREEN_400x240: return "400x240 15:9";
        case BIFROST_ASPECT_PILLARBOX_320x240:  return "320x240 4:3";
        case BIFROST_ASPECT_STRETCH_400x240:    return "400x240 Stretch";
        default:                                return "?";
    }
}

static const char *status_label(BifrostStatus st) {
    switch (st) {
        case BIFROST_OK:               return "OK";
        case BIFROST_ERR_NULL_ARG:     return "NULL";
        case BIFROST_ERR_TOO_LARGE:    return "BIG";
        case BIFROST_ERR_NO_SYNC:      return "NOSYNC";
        case BIFROST_ERR_BAD_MAGIC:    return "MAGIC";
        case BIFROST_ERR_BAD_VERSION:  return "VER";
        case BIFROST_ERR_CRC_MISMATCH: return "CRC";
        default:                       return "ERR";
    }
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --scene <0..4>             0=Cube+Pyr, 1=3x3 Grid, 2=Aspect, 3=Textured, 4=Lit\n"
        "  --angle <deg>              Initial rotation angle in degrees (default 0)\n"
        "  --aspect <15:9|4:3|stretch> Output aspect mode (default 15:9)\n"
        "  --scale <1|2|3>            Window scale factor over 400x240 (default 2)\n"
        "  --morton                   Decode via simulated LGYFB1 8x8 Morton RGBA8 (default)\n"
        "  --rgb555                   Decode directly from linear RGB555 VRAM_A\n"
        "  --wireframe                Render triangles as wireframe\n"
        "  --no-tex                   Disable texture sampling\n"
        "  --linear                   Use GL_LINEAR texture filtering (default GL_NEAREST)\n"
        "  --raw-vram                 Show raw 256x192 VRAM_A tunnel buffer\n"
        "  --vram-file <path>         Load static raw VRAM_A RGB555 file (up to 98,304 B)\n"
        "  --tcp <port>               Listen on 127.0.0.1:<port> for melonDS VRAM_A frames\n"
        "  --dump-ppm <path>          Render 1 frame, write exact 400x240 PPM, and exit\n"
        "  --frames <N>               Render N frames and exit\n"
        "  --help                     Show this help\n",
        argv0
    );
}

static bool parse_args(int argc, char **argv, AppConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->scene_id = BIFROST_SCENE_CUBE_PYRAMID;
    cfg->angle_deg = 0.0f;
    cfg->aspect = BIFROST_ASPECT_WIDESCREEN_400x240;
    cfg->scale = 2;
    cfg->use_morton = true;
    cfg->enable_textures = true;
    cfg->linear_filter = false;
    cfg->win_w = BIFROST_PC_WIDTH * cfg->scale;
    cfg->win_h = BIFROST_PC_HEIGHT * cfg->scale;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            print_usage(argv[0]);
            return false;
        } else if (strcmp(a, "--scene") == 0 && i + 1 < argc) {
            int s = atoi(argv[++i]);
            if (s < 0 || s >= (int)BIFROST_SCENE_COUNT) {
                fprintf(stderr, "Invalid --scene %d (expected 0..%d)\n", s, (int)BIFROST_SCENE_COUNT - 1);
                return false;
            }
            cfg->scene_id = (BifrostDemoSceneId)s;
        } else if (strcmp(a, "--angle") == 0 && i + 1 < argc) {
            cfg->angle_deg = (float)atof(argv[++i]);
        } else if (strcmp(a, "--aspect") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "15:9") == 0) {
                cfg->aspect = BIFROST_ASPECT_WIDESCREEN_400x240;
            } else if (strcmp(m, "4:3") == 0) {
                cfg->aspect = BIFROST_ASPECT_PILLARBOX_320x240;
            } else if (strcmp(m, "stretch") == 0) {
                cfg->aspect = BIFROST_ASPECT_STRETCH_400x240;
            } else {
                fprintf(stderr, "Invalid --aspect %s (expected 15:9, 4:3, or stretch)\n", m);
                return false;
            }
            cfg->aspect_user_override = true;
        } else if (strcmp(a, "--scale") == 0 && i + 1 < argc) {
            int sc = atoi(argv[++i]);
            if (sc < 1 || sc > 3) {
                fprintf(stderr, "Invalid --scale %d (expected 1..3)\n", sc);
                return false;
            }
            cfg->scale = sc;
        } else if (strcmp(a, "--morton") == 0) {
            cfg->use_morton = true;
        } else if (strcmp(a, "--rgb555") == 0) {
            cfg->use_morton = false;
        } else if (strcmp(a, "--wireframe") == 0) {
            cfg->wireframe = true;
        } else if (strcmp(a, "--no-tex") == 0) {
            cfg->enable_textures = false;
        } else if (strcmp(a, "--linear") == 0) {
            cfg->linear_filter = true;
        } else if (strcmp(a, "--raw-vram") == 0) {
            cfg->show_raw_vram = true;
        } else if (strcmp(a, "--vram-file") == 0 && i + 1 < argc) {
            cfg->vram_file = argv[++i];
        } else if (strcmp(a, "--tcp") == 0 && i + 1 < argc) {
            int port = atoi(argv[++i]);
            if (port < 1 || port > 65535) {
                fprintf(stderr, "Invalid --tcp port %d\n", port);
                return false;
            }
            cfg->tcp_port = (uint16_t)port;
        } else if (strcmp(a, "--dump-ppm") == 0 && i + 1 < argc) {
            cfg->dump_ppm = argv[++i];
        } else if (strcmp(a, "--frames") == 0 && i + 1 < argc) {
            cfg->max_frames = atoi(argv[++i]);
            if (cfg->max_frames < 1) {
                fprintf(stderr, "Invalid --frames value\n");
                return false;
            }
        } else {
            fprintf(stderr, "Unknown or incomplete argument: %s\n", a);
            print_usage(argv[0]);
            return false;
        }
    }

    if (cfg->vram_file && cfg->tcp_port != 0u) {
        fprintf(stderr, "Specify only one of --vram-file or --tcp\n");
        return false;
    }

    cfg->win_w = BIFROST_PC_WIDTH * cfg->scale;
    cfg->win_h = BIFROST_PC_HEIGHT * cfg->scale;
    if (cfg->dump_ppm && cfg->max_frames == 0) {
        cfg->max_frames = 1;
    }
    return true;
}

static double get_time_sec(void) {
#ifdef _WIN32
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)s_qpc_freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

static void sleep_sec(double sec) {
    if (sec <= 0.0) return;
#ifdef _WIN32
    DWORD ms = (DWORD)(sec * 1000.0);
    if (ms > 0u) Sleep(ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)((sec - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    nanosleep(&ts, NULL);
#endif
}

static void platform_set_title(const char *title);
static void platform_resize_client(int w, int h);

static void handle_key_action(const char *name) {
    if (strcmp(name, "quit") == 0) {
        s_cfg.quit = true;
    } else if (strcmp(name, "aspect") == 0) {
        s_cfg.aspect = (BifrostAspectMode)(((int)s_cfg.aspect + 1) % 3);
        s_cfg.aspect_user_override = true;
    } else if (strcmp(name, "next_scene") == 0) {
        s_cfg.scene_id = (BifrostDemoSceneId)(((int)s_cfg.scene_id + 1) % (int)BIFROST_SCENE_COUNT);
    } else if (strcmp(name, "prev_scene") == 0) {
        s_cfg.scene_id = (BifrostDemoSceneId)(((int)s_cfg.scene_id + (int)BIFROST_SCENE_COUNT - 1) % (int)BIFROST_SCENE_COUNT);
    } else if (strcmp(name, "pause") == 0) {
        s_cfg.paused = !s_cfg.paused;
    } else if (strcmp(name, "reset") == 0) {
        s_cfg.angle_deg = 0.0f;
    } else if (strcmp(name, "morton") == 0) {
        s_cfg.use_morton = !s_cfg.use_morton;
    } else if (strcmp(name, "wireframe") == 0) {
        s_cfg.wireframe = !s_cfg.wireframe;
    } else if (strcmp(name, "textures") == 0) {
        s_cfg.enable_textures = !s_cfg.enable_textures;
    } else if (strcmp(name, "filter") == 0) {
        s_cfg.linear_filter = !s_cfg.linear_filter;
    } else if (strcmp(name, "raw_vram") == 0) {
        s_cfg.show_raw_vram = !s_cfg.show_raw_vram;
    } else if (strcmp(name, "shot") == 0) {
        s_cfg.save_shot_req = true;
    } else if (strcmp(name, "scale1") == 0) {
        s_cfg.scale = 1;
        platform_resize_client(BIFROST_PC_WIDTH * 1, BIFROST_PC_HEIGHT * 1);
    } else if (strcmp(name, "scale2") == 0) {
        s_cfg.scale = 2;
        platform_resize_client(BIFROST_PC_WIDTH * 2, BIFROST_PC_HEIGHT * 2);
    } else if (strcmp(name, "scale3") == 0) {
        s_cfg.scale = 3;
        platform_resize_client(BIFROST_PC_WIDTH * 3, BIFROST_PC_HEIGHT * 3);
    }
}

#ifdef _WIN32
static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            s_cfg.quit = true;
            return 0;
        case WM_SIZE:
            s_cfg.win_w = (int)LOWORD(lp);
            s_cfg.win_h = (int)HIWORD(lp);
            if (s_cfg.win_w < BIFROST_PC_WIDTH)  s_cfg.win_w = BIFROST_PC_WIDTH;
            if (s_cfg.win_h < BIFROST_PC_HEIGHT) s_cfg.win_h = BIFROST_PC_HEIGHT;
            return 0;
        case WM_GETMINMAXINFO: {
            MINMAXINFO *mmi = (MINMAXINFO *)lp;
            RECT rc = { 0, 0, BIFROST_PC_WIDTH, BIFROST_PC_HEIGHT };
            DWORD style = WS_OVERLAPPEDWINDOW;
            AdjustWindowRect(&rc, style, FALSE);
            mmi->ptMinTrackSize.x = rc.right - rc.left;
            mmi->ptMinTrackSize.y = rc.bottom - rc.top;
            return 0;
        }
        case WM_KEYDOWN:
            switch (wp) {
                case VK_ESCAPE: case 'Q': handle_key_action("quit"); break;
                case 'A': case VK_TAB:    handle_key_action("aspect"); break;
                case VK_RIGHT: case 'N':  handle_key_action("next_scene"); break;
                case VK_LEFT:  case 'P':  handle_key_action("prev_scene"); break;
                case VK_SPACE:            handle_key_action("pause"); break;
                case 'R':                 handle_key_action("reset"); break;
                case 'M':                 handle_key_action("morton"); break;
                case 'W':                 handle_key_action("wireframe"); break;
                case 'T':                 handle_key_action("textures"); break;
                case 'F':                 handle_key_action("filter"); break;
                case 'V':                 handle_key_action("raw_vram"); break;
                case 'S':                 handle_key_action("shot"); break;
                case '1':                 handle_key_action("scale1"); break;
                case '2':                 handle_key_action("scale2"); break;
                case '3':                 handle_key_action("scale3"); break;
                default: break;
            }
            return 0;
        default:
            return DefWindowProcA(hwnd, msg, wp, lp);
    }
}

static bool platform_init(int client_w, int client_h) {
    QueryPerformanceFrequency(&s_qpc_freq);
    timeBeginPeriod(1);

    HINSTANCE hinst = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "BifrostPreviewWnd";
    if (!RegisterClassA(&wc)) {
        fprintf(stderr, "[win32] RegisterClassA failed\n");
        return false;
    }

    DWORD style = WS_OVERLAPPEDWINDOW;
    RECT rc = { 0, 0, client_w, client_h };
    AdjustWindowRect(&rc, style, FALSE);

    s_hwnd = CreateWindowA(
        wc.lpszClassName,
        "Project Bifrost PC Previewer (400x240)",
        style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        NULL, NULL, hinst, NULL
    );
    if (!s_hwnd) {
        fprintf(stderr, "[win32] CreateWindowA failed\n");
        return false;
    }

    s_hdc = GetDC(s_hwnd);
    if (!s_hdc) {
        fprintf(stderr, "[win32] GetDC failed\n");
        return false;
    }

    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 24;
    pfd.cDepthBits = 24;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int pf = ChoosePixelFormat(s_hdc, &pfd);
    if (pf == 0 || !SetPixelFormat(s_hdc, pf, &pfd)) {
        fprintf(stderr, "[win32] Choose/SetPixelFormat failed\n");
        return false;
    }

    s_hglrc = wglCreateContext(s_hdc);
    if (!s_hglrc || !wglMakeCurrent(s_hdc, s_hglrc)) {
        fprintf(stderr, "[win32] wglCreateContext/wglMakeCurrent failed\n");
        return false;
    }

    ShowWindow(s_hwnd, SW_SHOW);
    UpdateWindow(s_hwnd);
    return true;
}

static void platform_poll_events(void) {
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

static void platform_swap_buffers(void) {
    SwapBuffers(s_hdc);
}

static void platform_set_title(const char *title) {
    if (s_hwnd) SetWindowTextA(s_hwnd, title);
}

static void platform_resize_client(int w, int h) {
    if (!s_hwnd) return;
    RECT rc = { 0, 0, w, h };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(s_hwnd, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOMOVE | SWP_NOZORDER);
    s_cfg.win_w = w;
    s_cfg.win_h = h;
}

static void platform_shutdown(void) {
    if (s_hglrc) {
        wglMakeCurrent(NULL, NULL);
        wglDeleteContext(s_hglrc);
        s_hglrc = NULL;
    }
    if (s_hwnd && s_hdc) {
        ReleaseDC(s_hwnd, s_hdc);
        s_hdc = NULL;
    }
    if (s_hwnd) {
        DestroyWindow(s_hwnd);
        s_hwnd = NULL;
    }
    timeEndPeriod(1);
}

#else /* Linux / WSL X11 + GLX */

static bool platform_init(int client_w, int client_h) {
    s_dpy = XOpenDisplay(NULL);
    if (!s_dpy) {
        fprintf(stderr, "[x11] XOpenDisplay failed (is DISPLAY set?)\n");
        return false;
    }

    int screen = DefaultScreen(s_dpy);
    static int glx_attrs[] = {
        GLX_RGBA,
        GLX_DOUBLEBUFFER,
        GLX_RED_SIZE, 8,
        GLX_GREEN_SIZE, 8,
        GLX_BLUE_SIZE, 8,
        GLX_DEPTH_SIZE, 24,
        None
    };

    XVisualInfo *vi = glXChooseVisual(s_dpy, screen, glx_attrs);
    if (!vi) {
        fprintf(stderr, "[glx] glXChooseVisual failed\n");
        return false;
    }

    Window root = RootWindow(s_dpy, screen);
    Colormap cmap = XCreateColormap(s_dpy, root, vi->visual, AllocNone);
    XSetWindowAttributes swa;
    memset(&swa, 0, sizeof(swa));
    swa.colormap = cmap;
    swa.event_mask = ExposureMask | KeyPressMask | StructureNotifyMask;

    s_win = XCreateWindow(
        s_dpy, root, 0, 0, (unsigned int)client_w, (unsigned int)client_h, 0,
        vi->depth, InputOutput, vi->visual, CWColormap | CWEventMask, &swa
    );
    if (!s_win) {
        XFree(vi);
        fprintf(stderr, "[x11] XCreateWindow failed\n");
        return false;
    }

    XSizeHints hints;
    memset(&hints, 0, sizeof(hints));
    hints.flags = PMinSize;
    hints.min_width = BIFROST_PC_WIDTH;
    hints.min_height = BIFROST_PC_HEIGHT;
    XSetWMNormalHints(s_dpy, s_win, &hints);

    s_wm_delete = XInternAtom(s_dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(s_dpy, s_win, &s_wm_delete, 1);

    XStoreName(s_dpy, s_win, "Project Bifrost PC Previewer (400x240)");
    XMapWindow(s_dpy, s_win);
    XFlush(s_dpy);

    s_glx = glXCreateContext(s_dpy, vi, NULL, GL_TRUE);
    XFree(vi);
    if (!s_glx || !glXMakeCurrent(s_dpy, s_win, s_glx)) {
        fprintf(stderr, "[glx] glXCreateContext/glXMakeCurrent failed\n");
        return false;
    }
    return true;
}

static void platform_poll_events(void) {
    while (XPending(s_dpy) > 0) {
        XEvent ev;
        XNextEvent(s_dpy, &ev);
        if (ev.type == ClientMessage && (Atom)ev.xclient.data.l[0] == s_wm_delete) {
            s_cfg.quit = true;
        } else if (ev.type == ConfigureNotify) {
            s_cfg.win_w = ev.xconfigure.width;
            s_cfg.win_h = ev.xconfigure.height;
            if (s_cfg.win_w < BIFROST_PC_WIDTH)  s_cfg.win_w = BIFROST_PC_WIDTH;
            if (s_cfg.win_h < BIFROST_PC_HEIGHT) s_cfg.win_h = BIFROST_PC_HEIGHT;
        } else if (ev.type == KeyPress) {
            KeySym ks = XLookupKeysym(&ev.xkey, 0);
            switch (ks) {
                case XK_Escape: case XK_q: case XK_Q: handle_key_action("quit"); break;
                case XK_a: case XK_A: case XK_Tab:    handle_key_action("aspect"); break;
                case XK_Right: case XK_n: case XK_N:  handle_key_action("next_scene"); break;
                case XK_Left:  case XK_p: case XK_P:  handle_key_action("prev_scene"); break;
                case XK_space:                        handle_key_action("pause"); break;
                case XK_r: case XK_R:                 handle_key_action("reset"); break;
                case XK_m: case XK_M:                 handle_key_action("morton"); break;
                case XK_w: case XK_W:                 handle_key_action("wireframe"); break;
                case XK_t: case XK_T:                 handle_key_action("textures"); break;
                case XK_f: case XK_F:                 handle_key_action("filter"); break;
                case XK_v: case XK_V:                 handle_key_action("raw_vram"); break;
                case XK_s: case XK_S:                 handle_key_action("shot"); break;
                case XK_1:                            handle_key_action("scale1"); break;
                case XK_2:                            handle_key_action("scale2"); break;
                case XK_3:                            handle_key_action("scale3"); break;
                default: break;
            }
        }
    }
}

static void platform_swap_buffers(void) {
    glXSwapBuffers(s_dpy, s_win);
}

static void platform_set_title(const char *title) {
    if (s_dpy && s_win) {
        XStoreName(s_dpy, s_win, title);
    }
}

static void platform_resize_client(int w, int h) {
    if (s_dpy && s_win) {
        XResizeWindow(s_dpy, s_win, (unsigned int)w, (unsigned int)h);
        s_cfg.win_w = w;
        s_cfg.win_h = h;
    }
}

static void platform_shutdown(void) {
    if (s_dpy) {
        if (s_glx) {
            glXMakeCurrent(s_dpy, None, NULL);
            glXDestroyContext(s_dpy, s_glx);
            s_glx = NULL;
        }
        if (s_win) {
            XDestroyWindow(s_dpy, s_win);
            s_win = 0;
        }
        XCloseDisplay(s_dpy);
        s_dpy = NULL;
    }
}
#endif

static void update_title(void) {
    char title[256];
    const char *src_name = (s_app.src.kind == BIFROST_SRC_DEMO)
        ? bifrost_demo_scene_name(s_cfg.scene_id)
        : s_app.src.label;
    const char *mode_str = s_cfg.show_raw_vram
        ? "RAW-VRAM"
        : (s_cfg.use_morton ? "Morton" : "RGB555");

    snprintf(
        title, sizeof(title),
        "Bifrost PC | %s | %s | %.1f FPS | %lu tris/%lu b | %u tex %u dl | %u B | %s CRC:%04X | %s%s | %dx%s",
        aspect_label(s_cfg.aspect),
        src_name,
        s_app.measured_fps,
        (unsigned long)(s_app.nverts / 3u),
        (unsigned long)s_app.nbatches,
        (unsigned)s_app.gl.cache_active_count,
        (unsigned)s_app.dl_cache.active_count,
        (unsigned)s_app.last_hdr.payload_len,
        status_label(s_app.last_status),
        (unsigned)s_app.last_hdr.payload_crc16,
        mode_str,
        s_cfg.enable_textures ? (s_cfg.linear_filter ? "+TEX(L)" : "+TEX(N)") : "+NOTEX",
        s_cfg.scale,
        s_cfg.paused ? " [PAUSED]" : ""
    );
    platform_set_title(title);
}

static bool process_packet(uint8_t pkt_type, const uint8_t *payload, size_t len, bool *gx_pending) {
    if (pkt_type == BIFROST_PKT_TEX_DELTA) {
        return bifrost_tex_apply_delta(&s_app.tex_mem, payload, len) >= 0;
    }

    if (pkt_type == BIFROST_PKT_DL_DEF) {
        return bifrost_dl_cache_apply_packet(&s_app.dl_cache, payload, len) >= 0;
    }

    if (pkt_type == BIFROST_PKT_GXFIFO && len >= 4u) {
        memcpy(s_app.rx_last_good, payload, len);
        s_app.last_good_len = (uint32_t)len;
        if (gx_pending) {
            *gx_pending = true;
        }
        return true;
    }

    if (pkt_type == BIFROST_PKT_BUNDLE) {
        size_t cursor = 0u;
        BifrostSubPacketHeader sub;
        const uint8_t *sub_data = NULL;
        bool ok_any = false;
        while (bifrost_bundle_next(payload, len, &cursor, &sub, &sub_data)) {
            if (sub.pkt_type != BIFROST_PKT_BUNDLE) {
                if (process_packet(sub.pkt_type, sub_data, sub.len, gx_pending)) {
                    ok_any = true;
                }
            }
        }
        return ok_any;
    }

    return false;
}

static void execute_staged_gxfifo(void) {
    if (s_app.last_good_len < 4u) {
        return;
    }
    if (s_app.src.kind == BIFROST_SRC_DEMO) {
        bifrost_gx_init(&s_app.gx);
    } else {
        bifrost_gx_reset_frame(&s_app.gx);
    }
    s_app.nverts = bifrost_gx_execute_batched_cached(
        &s_app.gx,
        (const uint32_t *)s_app.rx_last_good,
        s_app.last_good_len >> 2u,
        &s_app.dl_cache,
        s_app.tris,
        BIFROST_PC_MAX_VERTS,
        s_app.batches,
        BIFROST_PC_MAX_BATCHES,
        &s_app.nbatches
    );
}

static void run_frame(const char *dump_ppm_path) {
    bool gx_pending = false;
    bool got_valid_pkt = false;

    if (s_app.src.kind == BIFROST_SRC_TCP) {
        for (int iter = 0; iter < 16; iter++) {
            bool updated = false;
            bool have_vram = bifrost_src_get_frame(
                &s_app.src,
                s_cfg.scene_id,
                s_cfg.angle_deg,
                s_cfg.aspect,
                s_app.frame_count,
                s_app.vram_a,
                &updated
            );
            if (!have_vram || !updated) {
                break;
            }

            BifrostPacketHeader hdr;
            memset(&hdr, 0, sizeof(hdr));
            BifrostStatus st;

            if (s_cfg.use_morton) {
                bifrost_sim_vram_to_morton_rgba8(s_app.vram_a, s_app.morton_rgba8);
                st = bifrost_decode_morton_rgba8_frame(
                    s_app.morton_rgba8, &hdr, s_app.rx_scratch, sizeof(s_app.rx_scratch)
                );
            } else {
                st = bifrost_decode_vram_frame(
                    s_app.vram_a, &hdr, s_app.rx_scratch, sizeof(s_app.rx_scratch)
                );
            }

            s_app.last_status = st;

            if (st == BIFROST_OK &&
                (hdr.pkt_type == BIFROST_PKT_GXFIFO ||
                 hdr.pkt_type == BIFROST_PKT_TEX_DELTA ||
                 hdr.pkt_type == BIFROST_PKT_DL_DEF ||
                 hdr.pkt_type == BIFROST_PKT_BUNDLE)) {
                s_app.last_good_flags = hdr.flags;
                s_app.last_hdr = hdr;
                s_app.hold_frames = BIFROST_HOLD_FRAMES;
                got_valid_pkt = true;

                if (!s_cfg.aspect_user_override) {
                    if (hdr.flags & BIFROST_FLAG_PILLARBOX_4_3) {
                        s_cfg.aspect = BIFROST_ASPECT_PILLARBOX_320x240;
                    } else if (hdr.flags & BIFROST_FLAG_WIDESCREEN_15_9) {
                        s_cfg.aspect = BIFROST_ASPECT_WIDESCREEN_400x240;
                    }
                }

                process_packet(hdr.pkt_type, s_app.rx_scratch, hdr.payload_len, &gx_pending);
            }
        }

        if (gx_pending) {
            execute_staged_gxfifo();
        } else if (!got_valid_pkt && s_app.hold_frames > 0u && s_app.last_good_len >= 4u) {
            s_app.hold_frames--;
        }
    } else {
        bool updated = false;
        bool have_vram = bifrost_src_get_frame(
            &s_app.src,
            s_cfg.scene_id,
            s_cfg.angle_deg,
            s_cfg.aspect,
            s_app.frame_count,
            s_app.vram_a,
            &updated
        );

        if (have_vram && (updated || s_app.src.kind == BIFROST_SRC_DEMO || s_app.frame_count == 0u)) {
            BifrostPacketHeader hdr;
            memset(&hdr, 0, sizeof(hdr));
            BifrostStatus st;

            if (s_cfg.use_morton) {
                bifrost_sim_vram_to_morton_rgba8(s_app.vram_a, s_app.morton_rgba8);
                st = bifrost_decode_morton_rgba8_frame(
                    s_app.morton_rgba8, &hdr, s_app.rx_scratch, sizeof(s_app.rx_scratch)
                );
            } else {
                st = bifrost_decode_vram_frame(
                    s_app.vram_a, &hdr, s_app.rx_scratch, sizeof(s_app.rx_scratch)
                );
            }

            s_app.last_status = st;

            if (st == BIFROST_OK &&
                (hdr.pkt_type == BIFROST_PKT_GXFIFO ||
                 hdr.pkt_type == BIFROST_PKT_TEX_DELTA ||
                 hdr.pkt_type == BIFROST_PKT_DL_DEF ||
                 hdr.pkt_type == BIFROST_PKT_BUNDLE)) {
                s_app.last_good_flags = hdr.flags;
                s_app.last_hdr = hdr;
                s_app.hold_frames = BIFROST_HOLD_FRAMES;

                if (s_app.src.kind != BIFROST_SRC_DEMO && !s_cfg.aspect_user_override) {
                    if (hdr.flags & BIFROST_FLAG_PILLARBOX_4_3) {
                        s_cfg.aspect = BIFROST_ASPECT_PILLARBOX_320x240;
                    } else if (hdr.flags & BIFROST_FLAG_WIDESCREEN_15_9) {
                        s_cfg.aspect = BIFROST_ASPECT_WIDESCREEN_400x240;
                    }
                }

                process_packet(hdr.pkt_type, s_app.rx_scratch, hdr.payload_len, &gx_pending);
                if (gx_pending) {
                    execute_staged_gxfifo();
                }
            } else if (s_app.hold_frames > 0u && s_app.last_good_len >= 4u) {
                s_app.hold_frames--;
                if (s_app.src.kind == BIFROST_SRC_DEMO) {
                    execute_staged_gxfifo();
                }
            }
        }
    }

    if (s_cfg.show_raw_vram) {
        bifrost_gl_render_raw_vram(&s_app.gl, s_app.vram_a);
    } else {
        bifrost_gl_render_3d(
            &s_app.gl, &s_app.gx, s_app.tris, s_app.nverts,
            &s_app.tex_mem, s_app.batches, s_app.nbatches,
            s_cfg.aspect, s_cfg.wireframe,
            s_cfg.enable_textures, s_cfg.linear_filter
        );
    }

    bifrost_gl_present(&s_app.gl, s_cfg.win_w, s_cfg.win_h, dump_ppm_path);
    platform_swap_buffers();

    if (!s_cfg.paused && s_app.src.kind == BIFROST_SRC_DEMO) {
        s_cfg.angle_deg += 1.5f;
        if (s_cfg.angle_deg >= 360.0f) s_cfg.angle_deg -= 360.0f;
    }
    s_app.frame_count++;
    s_app.fps_frames++;
}

int main(int argc, char **argv) {
    if (!parse_args(argc, argv, &s_cfg)) {
        return 1;
    }

    memset(&s_app, 0, sizeof(s_app));
    bifrost_gx_init(&s_app.gx);
    bifrost_tex_mem_init(&s_app.tex_mem);
    bifrost_dl_cache_init(&s_app.dl_cache);

    if (s_cfg.vram_file) {
        if (!bifrost_src_init_file(&s_app.src, s_cfg.vram_file)) {
            return 1;
        }
    } else if (s_cfg.tcp_port != 0u) {
        if (!bifrost_src_init_tcp(&s_app.src, s_cfg.tcp_port)) {
            return 1;
        }
    } else {
        bifrost_src_init_demo(&s_app.src);
    }

    if (!platform_init(s_cfg.win_w, s_cfg.win_h)) {
        bifrost_src_shutdown(&s_app.src);
        return 1;
    }

    bifrost_gl_init(&s_app.gl);
    update_title();

    const double frame_budget = 1.0 / BIFROST_TARGET_FPS;
    s_app.fps_timer_sec = get_time_sec();

    while (!s_cfg.quit) {
        double t_start = get_time_sec();
        platform_poll_events();
        if (s_cfg.quit) break;

        char shot_name[128];
        const char *ppm_path = NULL;
        uint32_t dump_target_frame = (s_cfg.max_frames > 0) ? (uint32_t)(s_cfg.max_frames - 1) : 0u;
        if (s_cfg.dump_ppm && s_app.frame_count == dump_target_frame) {
            ppm_path = s_cfg.dump_ppm;
        } else if (s_cfg.save_shot_req) {
            s_cfg.save_shot_req = false;
            snprintf(shot_name, sizeof(shot_name), "bifrost_frame_%u.ppm", (unsigned)s_app.frame_count);
            ppm_path = shot_name;
            fprintf(stderr, "[shot] Saving %s (400x240)\n", shot_name);
        }

        run_frame(ppm_path);

        if (ppm_path && s_cfg.dump_ppm) {
            printf(
                "Bifrost PC Capture: file=%s scene=%s aspect=%s decode=%s mode=%s "
                "pkt=0x%02X payload=%uB crc=0x%04X tris=%lu batches=%lu tex_cache=%u dl=%u\n",
                ppm_path,
                (s_app.src.kind == BIFROST_SRC_DEMO)
                    ? bifrost_demo_scene_name(s_cfg.scene_id)
                    : s_app.src.label,
                aspect_label(s_cfg.aspect),
                status_label(s_app.last_status),
                s_cfg.use_morton ? "Morton-RGBA8" : "Direct-RGB555",
                (unsigned)s_app.last_hdr.pkt_type,
                (unsigned)s_app.last_hdr.payload_len,
                (unsigned)s_app.last_hdr.payload_crc16,
                (unsigned long)(s_app.nverts / 3u),
                (unsigned long)s_app.nbatches,
                (unsigned)s_app.gl.cache_active_count,
                (unsigned)s_app.dl_cache.active_count
            );
            fflush(stdout);
        }

        double t_now = get_time_sec();
        double dt_fps = t_now - s_app.fps_timer_sec;
        if (dt_fps >= 0.25) {
            s_app.measured_fps = (double)s_app.fps_frames / dt_fps;
            s_app.fps_frames = 0u;
            s_app.fps_timer_sec = t_now;
        }

        if ((s_app.frame_count % 15u) == 0u) {
            update_title();
        }

        if (s_cfg.max_frames > 0 && (int)s_app.frame_count >= s_cfg.max_frames) {
            break;
        }

        double elapsed = get_time_sec() - t_start;
        if (elapsed < frame_budget) {
            sleep_sec(frame_budget - elapsed);
        }
    }

    bifrost_gl_shutdown(&s_app.gl);
    platform_shutdown();
    bifrost_src_shutdown(&s_app.src);
    return 0;
}
