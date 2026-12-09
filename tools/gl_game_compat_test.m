// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// OpenGL 4.1 3D Game Compatibility Suite (Minecraft / Source / Unity GL3 patterns):
// Exercises real game rendering paths through AppleMetalOpenGLRenderer -> RedNaviMTL:
//   1. 3D depth test + indexed draw (glDrawElementsBaseVertex) + std140 UBO + mat4
//   2. Texture sampling + discard + loops + conditional select + gl_FragCoord / gl_FrontFacing
//   3. Integer vertex attributes (glVertexAttribIPointer) + texelFetch + sampler2DArray
//   4. 4x MSAA renderbuffer + glBlitFramebuffer resolve
//   5. Multiple Render Targets (glDrawBuffers x2) + depth attachment
//   6. Shadow map depth texture + sampler2DShadow comparison

#import <Foundation/Foundation.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

static void report(const char *name, int fail, const char *detail) {
    if (fail) {
        g_fail++;
        printf("[FAIL] %-28s %s\n", name, detail ? detail : "");
    } else {
        g_pass++;
        printf("[PASS] %-28s %s\n", name, detail ? detail : "");
    }
}

static GLuint make_program(const char *vs_src, const char *fs_src, char *err, size_t err_cap) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vs_src, NULL);
    glCompileShader(vs);
    GLint ok = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glGetShaderInfoLog(vs, (GLsizei)err_cap, NULL, err);
        glDeleteShader(vs);
        return 0;
    }
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(fs);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glGetShaderInfoLog(fs, (GLsizei)err_cap, NULL, err);
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        glGetProgramInfoLog(prog, (GLsizei)err_cap, NULL, err);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

static int close_px(const uint8_t p[4], int r, int g, int b, int tol) {
    return abs((int)p[0] - r) <= tol && abs((int)p[1] - g) <= tol && abs((int)p[2] - b) <= tol;
}

// ----------------------------------------------------------------------------
// 1. 3D Depth + Indexed BaseVertex + std140 UBO
// ----------------------------------------------------------------------------
static void test_3d_depth_ubo_indexed(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location=0) in vec3 aPos;\n"
        "layout(location=1) in vec3 aCol;\n"
        "layout(std140) uniform Camera {\n"
        "  mat4 uMvp;\n"
        "  vec4 uTint;\n"
        "};\n"
        "out vec3 vCol;\n"
        "void main() {\n"
        "  vCol = aCol * uTint.rgb;\n"
        "  gl_Position = uMvp * vec4(aPos, 1.0);\n"
        "}\n";
    const char *fs =
        "#version 410 core\n"
        "in vec3 vCol;\n"
        "out vec4 oCol;\n"
        "void main() { oCol = vec4(vCol, 1.0); }\n";
    char log[512] = {0};
    GLuint prog = make_program(vs, fs, log, sizeof(log));
    if (!prog) { report("gl_3d_depth_ubo_indexed", 1, log); return; }

    GLuint fbo = 0, ctex = 0, drb = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &ctex);
    glBindTexture(GL_TEXTURE_2D, ctex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);
    glGenRenderbuffers(1, &drb);
    glBindRenderbuffer(GL_RENDERBUFFER, drb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 64, 64);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, drb);

    // 2 quads: 0..3 near green at z=-0.5, 4..7 far red at z=+0.5
    const float verts[] = {
        // dummy 2 verts so baseVertex=2 works
         0, 0, 0,  0, 0, 0,
         0, 0, 0,  0, 0, 0,
        // near quad (z = -0.5, green)
        -0.8f, -0.8f, -0.5f,  0.0f, 1.0f, 0.0f,
         0.8f, -0.8f, -0.5f,  0.0f, 1.0f, 0.0f,
         0.8f,  0.8f, -0.5f,  0.0f, 1.0f, 0.0f,
        -0.8f,  0.8f, -0.5f,  0.0f, 1.0f, 0.0f,
        // far quad (z = +0.5, red) drawn SECOND - must fail depth test
        -0.8f, -0.8f,  0.5f,  1.0f, 0.0f, 0.0f,
         0.8f, -0.8f,  0.5f,  1.0f, 0.0f, 0.0f,
         0.8f,  0.8f,  0.5f,  1.0f, 0.0f, 0.0f,
        -0.8f,  0.8f,  0.5f,  1.0f, 0.0f, 0.0f,
    };
    const uint16_t idx[] = { 0, 1, 2, 0, 2, 3 };
    struct { float mvp[16]; float tint[4]; } uboData = {
        .mvp = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 },
        .tint = { 1.0f, 0.5f, 1.0f, 1.0f }
    };

    GLuint vao = 0, vbo = 0, ebo = 0, ubo = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(3 * sizeof(float)));
    glGenBuffers(1, &ebo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);

    glGenBuffers(1, &ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(uboData), &uboData, GL_STATIC_DRAW);
    GLuint blk = glGetUniformBlockIndex(prog, "Camera");
    glUniformBlockBinding(prog, blk, 0);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);

    glViewport(0, 0, 64, 64);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glClearColor(0, 0, 1, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(prog);
    glDrawElementsBaseVertex(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0, 2);
    glDrawElementsBaseVertex(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0, 6);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    char msg[128];
    snprintf(msg, sizeof(msg), "center=(%u,%u,%u) want=(0,128,0) glErr=0x%x", px[0], px[1], px[2], glGetError());
    report("gl_3d_depth_ubo_indexed", !close_px(px, 0, 128, 0, 3), msg);

    glDeleteBuffers(1, &ubo);
    glDeleteBuffers(1, &ebo);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteRenderbuffers(1, &drb);
    glDeleteTextures(1, &ctex);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);
}

// ----------------------------------------------------------------------------
// 2. Loops, Branches, Discard, gl_FragCoord, gl_FrontFacing, dFdx/dFdy
// ----------------------------------------------------------------------------
static void test_branch_discard_loops(void) {
    const char *vs =
        "#version 410 core\n"
        "out vec2 vUv;\n"
        "void main() {\n"
        "  vec2 p[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
        "  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "  vUv = p[gl_VertexID] * 0.5 + 0.5;\n"
        "}\n";
    const char *fs =
        "#version 410 core\n"
        "in vec2 vUv;\n"
        "uniform int uIters;\n"
        "out vec4 oCol;\n"
        "void main() {\n"
        "  if (gl_FragCoord.x < 32.0) discard;\n"
        "  float acc = 0.0;\n"
        "  for (int i = 0; i < uIters; ++i) { acc += 0.125; }\n"
        "  float dx = abs(dFdx(vUv.x)) * 64.0;\n"
        "  float ff = gl_FrontFacing ? 1.0 : 0.0;\n"
        "  oCol = vec4(clamp(acc, 0.0, 1.0), clamp(dx, 0.0, 1.0), ff, 1.0);\n"
        "}\n";
    char log[512] = {0};
    GLuint prog = make_program(vs, fs, log, sizeof(log));
    if (!prog) { report("gl_branch_discard_loops", 1, log); return; }

    GLuint fbo = 0, ctex = 0, vao = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &ctex);
    glBindTexture(GL_TEXTURE_2D, ctex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);

    glViewport(0, 0, 64, 64);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0.2f, 0.2f, 0.2f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "uIters"), 4);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t left[4] = {0}, right[4] = {0};
    glReadPixels(16, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, left);
    glReadPixels(48, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, right);
    char msg[160];
    snprintf(msg, sizeof(msg), "left=(%u,%u,%u) want=(51,51,51) right=(%u,%u,%u) want=(128,255,255)",
             left[0], left[1], left[2], right[0], right[1], right[2]);
    int bad = !close_px(left, 51, 51, 51, 3) || !close_px(right, 128, 255, 255, 6);
    report("gl_branch_discard_loops", bad, msg);

    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &ctex);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);
}

// ----------------------------------------------------------------------------
// 3. Integer Vertex Attributes + sampler2DArray + texelFetch (Minecraft chunk)
// ----------------------------------------------------------------------------
static void test_int_attrib_texarray(void) {
    const char *vs =
        "#version 410 core\n"
        "layout(location=0) in vec2 aPos;\n"
        "layout(location=1) in uint aLayer;\n"
        "flat out uint vLayer;\n"
        "void main() { vLayer = aLayer; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char *fs =
        "#version 410 core\n"
        "flat in uint vLayer;\n"
        "uniform sampler2DArray uAtlas;\n"
        "out vec4 oCol;\n"
        "void main() { oCol = texelFetch(uAtlas, ivec3(0, 0, int(vLayer)), 0); }\n";
    char log[512] = {0};
    GLuint prog = make_program(vs, fs, log, sizeof(log));
    if (!prog) { report("gl_int_attrib_texarray", 1, log); return; }

    GLuint fbo = 0, ctex = 0, atlas = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &ctex);
    glBindTexture(GL_TEXTURE_2D, ctex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctex, 0);

    glGenTextures(1, &atlas);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    uint8_t layers[2 * 4] = { 255, 0, 0, 255,  0, 200, 100, 255 };
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, layers);

    struct V { float x, y; uint32_t layer; } verts[3] = {
        { -1, -1, 1 }, { 3, -1, 1 }, { -1, 3, 1 }
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct V), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribIPointer(1, 1, GL_UNSIGNED_INT, sizeof(struct V), (void *)offsetof(struct V, layer));

    glViewport(0, 0, 32, 32);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlas);
    glUniform1i(glGetUniformLocation(prog, "uAtlas"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t px[4] = {0};
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    char msg[128];
    snprintf(msg, sizeof(msg), "px=(%u,%u,%u) want=(0,200,100) glErr=0x%x", px[0], px[1], px[2], glGetError());
    report("gl_int_attrib_texarray", !close_px(px, 0, 200, 100, 2), msg);

    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &atlas);
    glDeleteTextures(1, &ctex);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);
}

// ----------------------------------------------------------------------------
// 4. 4x MSAA Renderbuffer + glBlitFramebuffer Resolve
// ----------------------------------------------------------------------------
static void test_msaa_blit_resolve(void) {
    const char *vs =
        "#version 410 core\n"
        "void main() {\n"
        "  vec2 p[3] = vec2[3](vec2(-0.5,-0.5), vec2(0.5,-0.5), vec2(0.0,0.5));\n"
        "  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "}\n";
    const char *fs =
        "#version 410 core\n"
        "out vec4 oCol;\n"
        "void main() { oCol = vec4(1.0, 0.5, 0.0, 1.0); }\n";
    char log[512] = {0};
    GLuint prog = make_program(vs, fs, log, sizeof(log));
    if (!prog) { report("gl_msaa_blit_resolve", 1, log); return; }

    GLuint msFbo = 0, msRb = 0, resFbo = 0, resTex = 0, vao = 0;
    glGenFramebuffers(1, &msFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glGenRenderbuffers(1, &msRb);
    glBindRenderbuffer(GL_RENDERBUFFER, msRb);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 64, 64);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, msRb);

    glGenFramebuffers(1, &resFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, resFbo);
    glGenTextures(1, &resTex);
    glBindTexture(GL_TEXTURE_2D, resTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, resTex, 0);

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glBindFramebuffer(GL_FRAMEBUFFER, msFbo);
    glViewport(0, 0, 64, 64);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, msFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, resFbo);
    glBlitFramebuffer(0, 0, 64, 64, 0, 0, 64, 64, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFinish();

    glBindFramebuffer(GL_READ_FRAMEBUFFER, resFbo);
    uint8_t inside[4] = {0}, outside[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, inside);
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, outside);
    char msg[128];
    snprintf(msg, sizeof(msg), "in=(%u,%u,%u) out=(%u,%u,%u) glErr=0x%x",
             inside[0], inside[1], inside[2], outside[0], outside[1], outside[2], glGetError());
    int bad = !close_px(inside, 255, 128, 0, 3) || !close_px(outside, 0, 0, 0, 2);
    report("gl_msaa_blit_resolve", bad, msg);

    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &resTex);
    glDeleteFramebuffers(1, &resFbo);
    glDeleteRenderbuffers(1, &msRb);
    glDeleteFramebuffers(1, &msFbo);
    glDeleteProgram(prog);
}

// ----------------------------------------------------------------------------
// 5. Multiple Render Targets (glDrawBuffers x2)
// ----------------------------------------------------------------------------
static void test_mrt_two_targets(void) {
    const char *vs =
        "#version 410 core\n"
        "void main() {\n"
        "  vec2 p[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
        "  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "}\n";
    const char *fs =
        "#version 410 core\n"
        "layout(location=0) out vec4 o0;\n"
        "layout(location=1) out vec4 o1;\n"
        "void main() { o0 = vec4(1.0, 1.0, 0.0, 1.0); o1 = vec4(0.0, 1.0, 1.0, 1.0); }\n";
    char log[512] = {0};
    GLuint prog = make_program(vs, fs, log, sizeof(log));
    if (!prog) { report("gl_mrt_two_targets", 1, log); return; }

    GLuint fbo = 0, tex[2] = {0}, vao = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(2, tex);
    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, tex[i], 0);
    }
    GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    glDrawBuffers(2, bufs);

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, 32, 32);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(prog);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t p0[4] = {0}, p1[4] = {0};
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p0);
    glReadBuffer(GL_COLOR_ATTACHMENT1);
    glReadPixels(16, 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p1);
    char msg[128];
    snprintf(msg, sizeof(msg), "rt0=(%u,%u,%u) rt1=(%u,%u,%u) glErr=0x%x",
             p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], glGetError());
    int bad = !close_px(p0, 255, 255, 0, 2) || !close_px(p1, 0, 255, 255, 2);
    report("gl_mrt_two_targets", bad, msg);

    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(2, tex);
    glDeleteFramebuffers(1, &fbo);
    glDeleteProgram(prog);
}

// ----------------------------------------------------------------------------
// 6. Depth Shadow Map + sampler2DShadow Comparison
// ----------------------------------------------------------------------------
static void test_shadow_map(void) {
    const char *vsDepth =
        "#version 410 core\n"
        "void main() {\n"
        "  vec2 p[3] = vec2[3](vec2(-1,-1), vec2(0,-1), vec2(-1,1));\n"
        "  gl_Position = vec4(p[gl_VertexID], -0.4, 1.0);\n" // z_ndc=-0.4 -> depth=0.3 on left
        "}\n";
    const char *fsDepth =
        "#version 410 core\n"
        "void main() {}\n";
    const char *vsLit =
        "#version 410 core\n"
        "out vec2 vUv;\n"
        "void main() {\n"
        "  vec2 p[3] = vec2[3](vec2(-1,-1), vec2(3,-1), vec2(-1,3));\n"
        "  gl_Position = vec4(p[gl_VertexID], 0.0, 1.0);\n"
        "  vUv = p[gl_VertexID] * 0.5 + 0.5;\n"
        "}\n";
    const char *fsLit =
        "#version 410 core\n"
        "in vec2 vUv;\n"
        "uniform sampler2DShadow uShadow;\n"
        "out vec4 oCol;\n"
        "void main() {\n"
        "  float s = texture(uShadow, vec3(vUv, 0.5));\n"
        "  oCol = vec4(s, s, s, 1.0);\n"
        "}\n";
    char log[512] = {0};
    GLuint pDepth = make_program(vsDepth, fsDepth, log, sizeof(log));
    if (!pDepth) { report("gl_shadow_map", 1, log); return; }
    GLuint pLit = make_program(vsLit, fsLit, log, sizeof(log));
    if (!pLit) { glDeleteProgram(pDepth); report("gl_shadow_map", 1, log); return; }

    GLuint shFbo = 0, shTex = 0, cFbo = 0, cTex = 0, vao = 0;
    glGenTextures(1, &shTex);
    glBindTexture(GL_TEXTURE_2D, shTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 64, 64, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    glGenFramebuffers(1, &shFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, shFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, shTex, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);

    glGenFramebuffers(1, &cFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, cFbo);
    glGenTextures(1, &cTex);
    glBindTexture(GL_TEXTURE_2D, cTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, cTex, 0);

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);

    // Shadow pass: left half depth = 0.3, right half cleared = 1.0
    glBindFramebuffer(GL_FRAMEBUFFER, shFbo);
    glViewport(0, 0, 64, 64);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
    glClearDepth(1.0);
    glClear(GL_DEPTH_BUFFER_BIT);
    glUseProgram(pDepth);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // Lit pass: compare ref=0.5 <= depth -> shadowed(0) on left (0.5<=0.3 false), lit(1) on right (0.5<=1.0 true)
    glBindFramebuffer(GL_FRAMEBUFFER, cFbo);
    glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, 64, 64);
    glClearColor(0.5f, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(pLit);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, shTex);
    glUniform1i(glGetUniformLocation(pLit, "uShadow"), 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t shd[4] = {0}, lit[4] = {0};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, shd);
    glReadPixels(56, 56, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, lit);
    char msg[128];
    snprintf(msg, sizeof(msg), "shd=%u(want 0) lit=%u(want 255) glErr=0x%x", shd[0], lit[0], glGetError());
    int bad = shd[0] > 4 || lit[0] < 250;
    report("gl_shadow_map", bad, msg);

    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &cTex);
    glDeleteFramebuffers(1, &cFbo);
    glDeleteTextures(1, &shTex);
    glDeleteFramebuffers(1, &shFbo);
    glDeleteProgram(pLit);
    glDeleteProgram(pDepth);
}

int main(int argc, char **argv) {
    GLint wantRid = argc > 1 ? (GLint)strtol(argv[1], NULL, 0) : 0x01027f00;
    CGLRendererInfoObj info = NULL;
    GLint nrend = 0;
    if (CGLQueryRendererInfo(0xffffffff, &info, &nrend) != kCGLNoError || !info) {
        fprintf(stderr, "CGLQueryRendererInfo failed\n");
        return 2;
    }
    GLint foundRid = 0;
    for (GLint i = 0; i < nrend; i++) {
        GLint rid = 0;
        CGLDescribeRenderer(info, i, kCGLRPRendererID, &rid);
        if (rid == wantRid) { foundRid = rid; break; }
    }
    CGLDestroyRendererInfo(info);
    if (!foundRid) {
        fprintf(stderr, "renderer 0x%08x not found\n", wantRid);
        return 2;
    }

    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core,
        kCGLPFARendererID, (CGLPixelFormatAttribute)foundRid,
        kCGLPFAAccelerated,
        kCGLPFAAllowOfflineRenderers,
        (CGLPixelFormatAttribute)0
    };
    CGLPixelFormatObj pf = NULL;
    GLint npf = 0;
    if (CGLChoosePixelFormat(attrs, &pf, &npf) != kCGLNoError || !pf) {
        fprintf(stderr, "CGLChoosePixelFormat failed\n");
        return 2;
    }
    CGLContextObj ctx = NULL;
    if (CGLCreateContext(pf, NULL, &ctx) != kCGLNoError || !ctx) {
        CGLDestroyPixelFormat(pf);
        fprintf(stderr, "CGLCreateContext failed\n");
        return 2;
    }
    CGLDestroyPixelFormat(pf);
    CGLSetCurrentContext(ctx);

    printf("=== RedNavi OpenGL 4.1 3D Game Compatibility Suite (%s) ===\n", (const char *)glGetString(GL_RENDERER));
    test_3d_depth_ubo_indexed();
    test_branch_discard_loops();
    test_int_attrib_texarray();
    test_msaa_blit_resolve();
    test_mrt_two_targets();
    test_shadow_map();
    printf("=== Summary: %d PASS, %d FAIL ===\n", g_pass, g_fail);

    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    return g_fail ? 1 : 0;
}
