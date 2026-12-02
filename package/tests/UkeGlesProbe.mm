// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone device regression. Run outside the compositor; stdout records
// each gate before advancing to the next OpenGLES/Metal interface.
#import <Foundation/Foundation.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#include <cstdio>
#include <thread>

static bool check(bool pass, const char *gate) {
    printf("%s %s\n", pass ? "PASS" : "FAIL", gate); fflush(stdout);
    return pass;
}

static GLuint shader(GLenum type, const char *text) {
    GLuint result = glCreateShader(type);
    glShaderSource(result, 1, &text, nullptr); glCompileShader(result);
    GLint compiled = 0; glGetShaderiv(result, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char log[2048] = {}; glGetShaderInfoLog(result, sizeof log, nullptr, log);
        printf("shader: %s\n", log); glDeleteShader(result); return 0;
    }
    return result;
}

static bool draw(EAGLRenderingAPI api) {
    // ES3 source exercises MagicBrush's requested API and its GLSL compiler.
    const char *vertex = api == kEAGLRenderingAPIOpenGLES3 ?
        "#version 300 es\nin vec2 position;void main(){gl_Position=vec4(position,0.,1.);}" :
        "attribute vec2 position;void main(){gl_Position=vec4(position,0.,1.);}";
    const char *fragment = api == kEAGLRenderingAPIOpenGLES3 ?
        "#version 300 es\nprecision mediump float;out vec4 color;void main(){color=vec4(0.,1.,0.,1.);}" :
        "precision mediump float;void main(){gl_FragColor=vec4(0.,1.,0.,1.);}";
    GLuint vs = shader(GL_VERTEX_SHADER, vertex), fs = shader(GL_FRAGMENT_SHADER, fragment);
    if (!check(vs && fs, "GLSL compile")) { if(vs)glDeleteShader(vs); if(fs)glDeleteShader(fs); return false; }
    GLuint program = glCreateProgram(); glAttachShader(program, vs); glAttachShader(program, fs);
    glBindAttribLocation(program, 0, "position"); glLinkProgram(program);
    glDeleteShader(vs); glDeleteShader(fs);
    GLint linked = 0; glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!check(linked, "GLSL link")) {
        char log[2048] = {}; glGetProgramInfoLog(program, sizeof log, nullptr, log);
        printf("program: %s\n", log); glDeleteProgram(program); return false;
    }
    GLuint texture=0, framebuffer=0, buffer=0, array=0;
    glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &framebuffer); glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    bool pass = check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "offscreen FBO");
    if (api == kEAGLRenderingAPIOpenGLES3) { glGenVertexArrays(1, &array); glBindVertexArray(array); }
    const GLfloat triangle[] = {-1.f,-1.f, 3.f,-1.f, -1.f,3.f};
    glGenBuffers(1, &buffer); glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof triangle, triangle, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr); glEnableVertexAttribArray(0);
    glViewport(0,0,16,16); glClearColor(1,0,0,1); glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(program); glDrawArrays(GL_TRIANGLES, 0, 3);
    GLubyte pixels[16*16*4] = {}; glReadPixels(0,0,16,16,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
    bool green = true;
    for (unsigned i=0; i<16*16; ++i)
        green &= pixels[4*i]==0 && pixels[4*i+1]==255 && pixels[4*i+2]==0 && pixels[4*i+3]==255;
    pass &= check(green && glGetError()==GL_NO_ERROR, "GPU draw and exact RGBA readback");
    glDeleteBuffers(1,&buffer); if(array)glDeleteVertexArrays(1,&array);
    glDeleteFramebuffers(1,&framebuffer); glDeleteTextures(1,&texture); glDeleteProgram(program);
    return pass;
}

static bool exercise(EAGLRenderingAPI api) {
    printf("API %lu\n", (unsigned long)api); fflush(stdout);
    EAGLContext *root = [[EAGLContext alloc] initWithAPI:api];
    if (!check(root != nil, "root EAGLContext")) return false;
    if (!check([EAGLContext setCurrentContext:root], "set current context")) return false;
    const GLubyte *version = glGetString(GL_VERSION), *renderer = glGetString(GL_RENDERER);
    printf("version=%s renderer=%s\n", version? (const char*)version : "nil", renderer? (const char*)renderer : "nil");
    GLuint sharedTexture = 0; glGenTextures(1, &sharedTexture); glBindTexture(GL_TEXTURE_2D, sharedTexture);
    const GLubyte pixel[4] = {0x12,0x34,0x56,0xff};
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,1,1,0,GL_RGBA,GL_UNSIGNED_BYTE,pixel); glFinish();
    [EAGLContext setCurrentContext:nil];
    bool workerPass = false;
    std::thread worker([&] { @autoreleasepool {
        EAGLContext *shared = [[EAGLContext alloc] initWithAPI:api sharegroup:root.sharegroup];
        if (!check(shared != nil, "shared EAGLContext on render thread")) return;
        if (!check([EAGLContext setCurrentContext:shared], "render thread current context")) return;
        workerPass = check(glIsTexture(sharedTexture), "shared texture visibility");
        workerPass &= draw(api);
        [EAGLContext setCurrentContext:nil];
    }}); worker.join();
    if ([EAGLContext setCurrentContext:root]) { glDeleteTextures(1,&sharedTexture); [EAGLContext setCurrentContext:nil]; }
    return workerPass;
}

int main() { @autoreleasepool {
    bool es3 = exercise(kEAGLRenderingAPIOpenGLES3);
    bool es2 = exercise(kEAGLRenderingAPIOpenGLES2);
    return check(es3 && es2, "OpenGLES regression complete") ? 0 : 1;
}}
