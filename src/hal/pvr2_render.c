/**
 * PowerVR2 OpenGL Renderer
 *
 * Renders PVR2 triangle lists using OpenGL 3.3 core.
 * Currently renders colored triangles without texturing.
 */

#include "hal/pvr2.h"
#include "hal/dc_hardware.h"
#include "recompiler/sh4_cpu.h"
#include <stdlib.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef HAS_OPENGL

#include <GL/glew.h>

static GLuint g_shader;
static GLuint g_vao;
static GLuint g_vbo;
static GLint  g_uniform_screen_size;
static int    g_width = 640;
static int    g_height = 480;

/* Vertex shader: PVR2 screen-space coords -> clip space. z is 1/w; giving
 * GL a clip w of 1/z makes it interpolate UVs and colours perspective-correct,
 * as the PVR2 does. Depth is 1/(1+z): nearer (larger 1/w) is smaller. */
static const char *vert_shader_src =
    "#version 330 core\n"
    "layout(location = 0) in vec3 aPos;\n"
    "layout(location = 1) in vec2 aUV;\n"
    "layout(location = 2) in vec4 aColor;\n"
    "out vec4 vColor;\n"
    "out vec2 vUV;\n"
    "uniform vec2 uScreenSize;\n"
    "void main() {\n"
    "    float iw = aPos.z > 1e-8 ? aPos.z : 1e-8;\n"
    "    float w = 1.0 / iw;\n"
    "    float x = (aPos.x / uScreenSize.x) * 2.0 - 1.0;\n"
    "    float y = 1.0 - (aPos.y / uScreenSize.y) * 2.0;\n"
    "    float d = 1.0 / (1.0 + iw);\n"
    "    gl_Position = vec4(x * w, y * w, (d * 2.0 - 1.0) * w, w);\n"
    "    vColor = aColor;\n"
    "    vUV = aUV;\n"
    "}\n";

/* Fragment shader: TSP texture/shading instruction, alpha handling and the
 * punch-through alpha test. */
static const char *frag_shader_src =
    "#version 330 core\n"
    "in vec4 vColor;\n"
    "in vec2 vUV;\n"
    "out vec4 FragColor;\n"
    "uniform sampler2D uTex;\n"
    "uniform int uTextured;\n"
    "uniform int uShading;\n"     /* 0 decal, 1 modulate, 2 decal alpha, 3 modulate alpha */
    "uniform int uIgnoreTexA;\n"
    "uniform int uUseAlpha;\n"
    "uniform int uPunch;\n"
    "uniform float uAlphaRef;\n"
    "void main() {\n"
    "    vec4 c = vColor;\n"
    "    if (uUseAlpha == 0) c.a = 1.0;\n"
    "    if (uTextured != 0) {\n"
    "        vec4 t = texture(uTex, vUV);\n"
    "        if (uIgnoreTexA != 0) t.a = 1.0;\n"
    "        if (uShading == 0) c = t;\n"
    "        else if (uShading == 1) c = vec4(t.rgb * c.rgb, t.a);\n"
    "        else if (uShading == 2) c = vec4(mix(c.rgb, t.rgb, t.a), c.a);\n"
    "        else c = t * c;\n"
    "    }\n"
    "    if (uPunch != 0 && c.a < uAlphaRef) discard;\n"
    "    FragColor = c;\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);

    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "[PVR2] Shader compile error: %s\n", log);
    }
    return shader;
}

int pvr2_render_init(int width, int height) {
    g_width = width;
    g_height = height;

    /* Initialize GLEW */
    glewExperimental = GL_TRUE;
    GLenum err = glewInit();
    if (err != GLEW_OK) {
        fprintf(stderr, "[PVR2] GLEW init failed: %s\n", glewGetErrorString(err));
        return -1;
    }
    /* Clear any GL error from glewInit */
    while (glGetError() != GL_NO_ERROR) {}

    printf("[PVR2] OpenGL %s (%s)\n",
           glGetString(GL_VERSION), glGetString(GL_RENDERER));

    /* Create shader program */
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vert_shader_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, frag_shader_src);

    g_shader = glCreateProgram();
    glAttachShader(g_shader, vs);
    glAttachShader(g_shader, fs);
    glLinkProgram(g_shader);

    GLint ok;
    glGetProgramiv(g_shader, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(g_shader, sizeof(log), NULL, log);
        fprintf(stderr, "[PVR2] Shader link error: %s\n", log);
        return -1;
    }

    glDeleteShader(vs);
    glDeleteShader(fs);

    g_uniform_screen_size = glGetUniformLocation(g_shader, "uScreenSize");

    /* Create VAO/VBO */
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);

    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);

    /* Vertex layout: PVR2RenderVertex = { x,y,z, u,v, r,g,b,a } */
    /* Position (vec3) at location 0, offset 0 */
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)0);
    glEnableVertexAttribArray(0);

    /* UV (vec2) at location 1, offset 12 */
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);

    /* Color (vec4) at location 2, offset 20 */
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)(5 * sizeof(float)));
    glEnableVertexAttribArray(2);

    glBindVertexArray(0);

    /* Initial GL state */
    glViewport(0, 0, width, height);
    glClearColor(0.0f, 0.0f, 0.1f, 1.0f);
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);

    printf("[PVR2] Renderer initialized (%dx%d)\n", width, height);
    return 0;
}

void pvr2_render_destroy(void) {
    if (g_vbo) { glDeleteBuffers(1, &g_vbo); g_vbo = 0; }
    if (g_vao) { glDeleteVertexArrays(1, &g_vao); g_vao = 0; }
    if (g_shader) { glDeleteProgram(g_shader); g_shader = 0; }
}


/* ---- Framebuffer presentation ------------------------------------------ */

static GLuint g_fb_tex = 0;
static GLuint g_fb_shader = 0;
static GLuint g_fb_vao = 0, g_fb_vbo = 0;
static unsigned char *g_fb_pixels = NULL;
static int g_fb_logged = 0;

static const char *fb_vert_src =
    "#version 330 core\n"
    "layout(location=0) in vec2 pos;\n"
    "out vec2 uv;\n"
    "void main(){ uv = vec2((pos.x+1.0)*0.5, 1.0-(pos.y+1.0)*0.5);\n"
    "             gl_Position = vec4(pos,0.0,1.0); }\n";

static const char *fb_frag_src =
    "#version 330 core\n"
    "in vec2 uv; out vec4 frag; uniform sampler2D fb;\n"
    "void main(){ frag = texture(fb, uv); }\n";

static void fb_init(void) {
    if (g_fb_tex)
        return;
    GLuint vs = compile_shader(GL_VERTEX_SHADER, fb_vert_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fb_frag_src);
    g_fb_shader = glCreateProgram();
    glAttachShader(g_fb_shader, vs);
    glAttachShader(g_fb_shader, fs);
    glLinkProgram(g_fb_shader);
    glDeleteShader(vs);
    glDeleteShader(fs);

    static const float quad[] = { -1,-1,  1,-1,  -1, 1,   1,-1,  1, 1,  -1, 1 };
    glGenVertexArrays(1, &g_fb_vao);
    glGenBuffers(1, &g_fb_vbo);
    glBindVertexArray(g_fb_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_fb_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);

    glGenTextures(1, &g_fb_tex);
    glBindTexture(GL_TEXTURE_2D, g_fb_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

int pvr2_present_framebuffer(uint32_t fb_addr, uint32_t fb_ctrl, int width, int height) {
    const uint8_t *vram = sh4_get_vram_ptr();
    if (!vram || width <= 0 || height <= 0)
        return 0;

    fb_init();
    if (!g_fb_pixels)
        g_fb_pixels = (unsigned char *)malloc(1024 * 1024 * 4);
    if (!g_fb_pixels)
        return 0;

    /* FB_R_CTRL bits 2:0 select the scanout format. */
    int fmt = (int)(fb_ctrl & 0x7);
    uint32_t base = fb_addr & 0x00FFFFFF;
    if (base >= DC_VRAM_SIZE)
        base = 0;

    int nonzero = 0;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint32_t r = 0, g = 0, b = 0;
            if (fmt == 0 || fmt == 1) {                 /* RGB555 / RGB565 */
                uint32_t off = base + (uint32_t)(y * width + x) * 2;
                if (off + 1 >= DC_VRAM_SIZE) continue;
                uint16_t p = (uint16_t)(vram[off] | (vram[off + 1] << 8));
                if (fmt == 0) {
                    r = ((p >> 10) & 0x1F) << 3;
                    g = ((p >> 5) & 0x1F) << 3;
                    b = (p & 0x1F) << 3;
                } else {
                    r = ((p >> 11) & 0x1F) << 3;
                    g = ((p >> 5) & 0x3F) << 2;
                    b = (p & 0x1F) << 3;
                }
                if (p) nonzero++;
            } else if (fmt == 2) {                      /* RGB888, 3 bytes */
                uint32_t off = base + (uint32_t)(y * width + x) * 3;
                if (off + 2 >= DC_VRAM_SIZE) continue;
                b = vram[off]; g = vram[off + 1]; r = vram[off + 2];
                if (r | g | b) nonzero++;
            } else {                                    /* 0888 / 8888 */
                uint32_t off = base + (uint32_t)(y * width + x) * 4;
                if (off + 3 >= DC_VRAM_SIZE) continue;
                b = vram[off]; g = vram[off + 1]; r = vram[off + 2];
                if (r | g | b) nonzero++;
            }
            unsigned char *px = g_fb_pixels + ((size_t)y * width + x) * 4;
            px[0] = (unsigned char)r; px[1] = (unsigned char)g;
            px[2] = (unsigned char)b; px[3] = 255;
        }
    }

    /* If the scanout window is blank, say whether VRAM holds anything at all
     * and where - during bring-up "nothing on screen" and "nothing anywhere"
     * are very different problems. */
    if (g_fb_logged < 3 && nonzero == 0) {
        size_t used = 0, first = (size_t)-1;
        for (size_t i = 0; i < DC_VRAM_SIZE; i += 4) {
            if (*(const uint32_t *)(vram + i)) {
                used++;
                if (first == (size_t)-1) first = i;
            }
        }
        printf("[PVR2] VRAM: %zu non-zero words, first at 0x%06zX\n", used, first == (size_t)-1 ? (size_t)0 : first);
    }

    if (g_fb_logged < 3) {
        g_fb_logged++;
        printf("[PVR2] present: addr 0x%06X fmt %d %dx%d, %d non-black pixels\n",
               base, fmt, width, height, nonzero);
    }

    /* Nothing in the framebuffer. Draw it anyway and we paint black over the
     * frame the tile accelerator just rendered - two presenters, one window,
     * and the empty one wins because it runs last. Leave the rendered frame
     * where it is; the caller skips its swap on a zero return. */
    if (!nonzero)
        return 0;

    glBindTexture(GL_TEXTURE_2D, g_fb_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, g_fb_pixels);

    glDisable(GL_DEPTH_TEST);
    glUseProgram(g_fb_shader);
    glBindVertexArray(g_fb_vao);
    glBindTexture(GL_TEXTURE_2D, g_fb_tex);
    glDrawArrays(GL_TRIANGLES, 0, 6);

    return nonzero;
}

int pvr2_screenshot(const char *path) {
    unsigned char *px = (unsigned char *)malloc((size_t)g_width * g_height * 3);
    if (!px)
        return -1;
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, g_width, g_height, GL_RGB, GL_UNSIGNED_BYTE, px);

    FILE *f = fopen(path, "wb");
    if (!f) { free(px); return -1; }
    fprintf(f, "P6\n%d %d\n255\n", g_width, g_height);
    /* OpenGL hands back the bottom row first; a PPM starts at the top. */
    for (int y = g_height - 1; y >= 0; y--)
        fwrite(px + (size_t)y * g_width * 3, 1, (size_t)g_width * 3, f);
    fclose(f);
    free(px);
    printf("[PVR2] wrote %s (%dx%d)\n", path, g_width, g_height);
    return 0;
}

/* ---- textures ---- */
#define TEX_CACHE 1024
typedef struct { uint32_t tsp_key, tcw, gen, pal_gen; GLuint tex; unsigned used; } TexEntry;
static TexEntry g_tc[TEX_CACHE];
static unsigned g_tc_clock;
static uint32_t *g_tex_buf;
static uint32_t g_pal_gen = 1, g_pal_hash;
static unsigned g_decodes, g_decoded_texels;
static GLint u_tex, u_textured, u_shading, u_ignta, u_usea, u_punch, u_aref;

/* Newest write stamp of any VRAM page the texture reads. */
static uint32_t tex_vram_gen(uint32_t tsp, uint32_t tcw) {
    uint32_t start, len;
    pvr2_tex_range(tsp, tcw, &start, &len);
    uint32_t a = start >> SH4_VRAM_PAGE_SHIFT;
    uint32_t b = (start + len - 1) >> SH4_VRAM_PAGE_SHIFT;
    uint32_t g = 0, npages = 0x800000u >> SH4_VRAM_PAGE_SHIFT;
    for (uint32_t i = a; i <= b; i++) {
        uint32_t v = g_vram_page_gen[i & (npages - 1)];
        if (v > g) g = v;
    }
    return g;
}

/* Palette RAM is a Holly register block, not VRAM: hash it once a frame. */
static void update_pal_gen(void) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < 1024; i++) h = (h ^ dc_hw_peek_reg(0x005F9000 + i * 4)) * 16777619u;
    h ^= dc_hw_peek_reg(0x005F8108);
    if (h != g_pal_hash) { g_pal_hash = h; g_pal_gen++; }
}

static GLuint get_texture(uint32_t tsp, uint32_t tcw) {
    int w, h;
    pvr2_tex_size(tsp, &w, &h);
    uint32_t key = tsp & 0x3F;
    int fmt = (tcw >> 27) & 7;
    uint32_t pg = (fmt == 5 || fmt == 6) ? g_pal_gen : 0;
    uint32_t vg = tex_vram_gen(tsp, tcw);
    TexEntry *victim = &g_tc[0], *hit = NULL;
    for (int i = 0; i < TEX_CACHE; i++) {
        TexEntry *e = &g_tc[i];
        if (e->tex && e->tcw == tcw && e->tsp_key == key) { hit = e; break; }
        if (!e->tex || e->used < victim->used) victim = e;
    }
    if (hit && hit->gen >= vg && hit->pal_gen == pg) {
        hit->used = ++g_tc_clock;
        return hit->tex;
    }
    if (!g_tex_buf) g_tex_buf = (uint32_t *)malloc(1024 * 1024 * 4);
    g_decodes++; g_decoded_texels += (unsigned)(w * h);
    if (pvr2_tex_decode(tsp, tcw, g_tex_buf) != 0) return 0;
    TexEntry *e = hit ? hit : victim;
    if (!e->tex) glGenTextures(1, &e->tex);
    glBindTexture(GL_TEXTURE_2D, e->tex);
    if (hit) glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, g_tex_buf);
    else     glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_tex_buf);
    e->tcw = tcw; e->tsp_key = key; e->gen = g_vram_gen; e->pal_gen = pg;
    e->used = ++g_tc_clock;
    return e->tex;
}

/* Per-frame decode cache: a texture used by many batches is decoded once. */
typedef struct { uint32_t tsp_key, tcw; GLuint tex; } FrameTex;
static FrameTex g_ft[1024]; static int g_nft;

static GLuint frame_texture(uint32_t tsp, uint32_t tcw) {
    uint32_t key = tsp & 0x3F;
    for (int i = 0; i < g_nft; i++)
        if (g_ft[i].tcw == tcw && g_ft[i].tsp_key == key) return g_ft[i].tex;
    GLuint t = get_texture(tsp, tcw);
    if (g_nft < 1024) { g_ft[g_nft].tcw = tcw; g_ft[g_nft].tsp_key = key; g_ft[g_nft].tex = t; g_nft++; }
    return t;
}

static GLenum blend_factor(int f, int is_src) {
    switch (f & 7) {
    case 0: return GL_ZERO;
    case 1: return GL_ONE;
    case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;
    case 3: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 4: return GL_SRC_ALPHA;
    case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return GL_DST_ALPHA;
    default: return GL_ONE_MINUS_DST_ALPHA;
    }
}

static GLenum depth_func(uint32_t isp) {
    /* PVR compares 1/w; our depth is decreasing in 1/w, so the sense flips. */
    switch ((isp >> 29) & 7) {
    case 0: return GL_NEVER;
    case 1: return GL_GREATER;
    case 2: return GL_EQUAL;
    case 3: return GL_GEQUAL;
    case 4: return GL_LESS;
    case 5: return GL_NOTEQUAL;
    case 6: return GL_LEQUAL;
    default: return GL_ALWAYS;
    }
}

static void bg_clear(void) {
    /* The background plane's colour is the packed colour of its first vertex
     * (ISP_BACKGND_T at 0x005F808C points at it in VRAM). */
    const uint8_t *vram = sh4_get_vram_ptr();
    uint32_t bgt = dc_hw_peek_reg(0x005F808C);
    uint32_t pb  = dc_hw_peek_reg(0x005F8020);   /* PARAM_BASE */
    float r = 0, g = 0, b = 0;
    if (vram) {
        uint32_t tag = (bgt >> 3) & 0x1FFFFF;    /* in 32-bit words */
        int skip = (bgt >> 24) & 7;
        int texd = (bgt >> 27) & 1 ? 0 : 0;
        (void)texd;
        uint32_t a = (pb & 0xF00000) + tag * 4;
        uint32_t isp = *(const uint32_t *)(vram + (a & (DC_VRAM_SIZE - 4)));
        int textured = (isp >> 25) & 1;
        uint32_t col_off = a + 12 + 12 + (textured ? 8 : 0);   /* ISP,TSP,TCW, xyz, [uv] */
        (void)skip;
        uint32_t c = *(const uint32_t *)(vram + (col_off & (DC_VRAM_SIZE - 4)));
        r = ((c >> 16) & 0xFF) / 255.0f; g = ((c >> 8) & 0xFF) / 255.0f; b = (c & 0xFF) / 255.0f;
    }
    glClearColor(r, g, b, 1.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

void pvr2_render_frame(void) {
    static int inited = 0;
    if (!inited) {
        inited = 1;
        u_tex = glGetUniformLocation(g_shader, "uTex");
        u_textured = glGetUniformLocation(g_shader, "uTextured");
        u_shading = glGetUniformLocation(g_shader, "uShading");
        u_ignta = glGetUniformLocation(g_shader, "uIgnoreTexA");
        u_usea = glGetUniformLocation(g_shader, "uUseAlpha");
        u_punch = glGetUniformLocation(g_shader, "uPunch");
        u_aref = glGetUniformLocation(g_shader, "uAlphaRef");
    }
    g_nft = 0;
    update_pal_gen();
    glViewport(0, 0, g_width, g_height);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    bg_clear();

    glUseProgram(g_shader);
    glUniform2f(g_uniform_screen_size, (float)g_width, (float)g_height);
    glUniform1i(u_tex, 0);
    glUniform1f(u_aref, (dc_hw_peek_reg(0x005F811C) & 0xFF) / 255.0f);
    glActiveTexture(GL_TEXTURE0);

    glBindVertexArray(g_vao);
    /* Bind our own buffer before uploading into it: GL_ARRAY_BUFFER is global
     * state and the framebuffer present binds its own quad buffer there. */
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);

    static const int draw_order[] = { PVR2_LIST_OPAQUE, PVR2_LIST_PUNCHTHRU, PVR2_LIST_TRANS };
    for (int i = 0; i < 3; i++) {
        int lt = draw_order[i];
        const PVR2TriList *list = pvr2_ta_get_list(lt);
        if (!list || list->count == 0) continue;
        int nb = 0;
        const PVR2Batch *bt = pvr2_ta_get_batches(lt, &nb);

        glBufferData(GL_ARRAY_BUFFER,
                     (GLsizeiptr)(list->count * sizeof(PVR2RenderVertex)),
                     list->vertices, GL_STREAM_DRAW);
        glUniform1i(u_punch, lt == PVR2_LIST_PUNCHTHRU);

        for (int k = 0; k < nb; k++) {
            const PVR2Batch *b = &bt[k];
            int textured = (b->pcw >> 3) & 1;
            uint32_t tsp = b->tsp;
            glUniform1i(u_textured, textured);
            glUniform1i(u_shading, (tsp >> 6) & 3);
            glUniform1i(u_ignta, (tsp >> 19) & 1);
            glUniform1i(u_usea, (tsp >> 20) & 1);
            if (textured) {
                GLuint t = frame_texture(tsp, b->tcw);
                glBindTexture(GL_TEXTURE_2D, t);
                GLint filt = ((tsp >> 13) & 3) ? GL_LINEAR : GL_NEAREST;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
                int clampu = (tsp >> 16) & 1, clampv = (tsp >> 15) & 1;
                int flipu = (tsp >> 18) & 1, flipv = (tsp >> 17) & 1;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                    clampu ? GL_CLAMP_TO_EDGE : flipu ? GL_MIRRORED_REPEAT : GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                    clampv ? GL_CLAMP_TO_EDGE : flipv ? GL_MIRRORED_REPEAT : GL_REPEAT);
            }
            if (lt == PVR2_LIST_TRANS) {
                glEnable(GL_BLEND);
                glBlendFunc(blend_factor(tsp >> 29, 1), blend_factor(tsp >> 26, 0));
                glDepthMask(GL_FALSE);
                glDepthFunc(depth_func(b->isp));
            } else {
                glDisable(GL_BLEND);
                glDepthMask((b->isp >> 26) & 1 ? GL_FALSE : GL_TRUE);  /* Z write disable */
                glDepthFunc(depth_func(b->isp));
            }
            int cull = (b->isp >> 27) & 3;
            if (cull >= 2) {
                glEnable(GL_CULL_FACE);
                glCullFace(cull == 2 ? GL_BACK : GL_FRONT);
            } else glDisable(GL_CULL_FACE);
            glDrawArrays(GL_TRIANGLES, b->start, b->count);
        }
    }

    { static int bl = -1; static unsigned fr = 0;
      if (bl < 0) bl = getenv("DCRECOMP_BATCHLOG") ? 1 : 0;
      if (bl && (++fr % 60) == 0) {
          int n0, n1, n2;
          pvr2_ta_get_batches(PVR2_LIST_OPAQUE, &n0); pvr2_ta_get_batches(PVR2_LIST_PUNCHTHRU, &n1);
          pvr2_ta_get_batches(PVR2_LIST_TRANS, &n2);
          printf("[BATCH] op=%d pt=%d tr=%d textures=%d decodes/60f=%u texels=%u\n", n0, n1, n2, g_nft, g_decodes, g_decoded_texels); g_decodes = g_decoded_texels = 0;
      } }
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    glDepthFunc(GL_LESS);
    glBindVertexArray(0);
    glUseProgram(0);
}

void pvr2_render_resize(int width, int height) {
    g_width = width;
    g_height = height;
    glViewport(0, 0, width, height);
}

#else /* !HAS_OPENGL */

int pvr2_render_init(int w, int h) {
    (void)w; (void)h;
    printf("[PVR2] Renderer disabled (no OpenGL)\n");
    return 0;
}
void pvr2_render_destroy(void) {}
void pvr2_render_frame(void) {}
int pvr2_present_framebuffer(uint32_t a, uint32_t c, int w, int h) {
    (void)a; (void)c; (void)w; (void)h; return 0;
}
void pvr2_render_resize(int w, int h) { (void)w; (void)h; }
int pvr2_screenshot(const char *path) { (void)path; return -1; } /* nothing drawn to read back */

#endif /* HAS_OPENGL */
