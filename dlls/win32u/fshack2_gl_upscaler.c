/*
 * Fullscreen hack OpenGL upscalers
 *
 * Copyright 2026 pythonlover02
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <math.h>
#include <pthread.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "win32u_private.h"
#include "ntuser_private.h"
#include "fshack2_gl_upscaler.h"
#include "fshack2_glsl.h"

WINE_DEFAULT_DEBUG_CHANNEL(wgl);

enum
{
    EASU_CONSTANT_COUNT = 4,
    EASU_GATHER_COUNT = 4,
    MAX_SHADER_SOURCES = 6,
    SHADER_LOG_SIZE = 1024,
};

static const GLint UPSCALER_TEXTURE_FORMAT = GL_RGB10_A2;
static const GLint TEXTURE_UNIT_INDEX = 0;
static const GLuint RAMP_BINDING = 0;
static const GLsizei FULLSCREEN_STRIP_VERTEX_COUNT = 4;
static const float SHARPNESS_UNITS_PER_STOP = 10.0f;
static const float TEXEL_CENTER = 0.5f;
static const float EASU_GATHER_OFFSETS[EASU_GATHER_COUNT][2] =
{
    { 1.0f, -1.0f},
    {-1.0f,  2.0f},
    { 1.0f,  2.0f},
    { 0.0f,  4.0f},
};

static const char GLSL_VERSION_GATHER[] = "#version 400\n";
static const char GLSL_VERSION_FETCH[] = "#version 330\n";
static const char DEFINE_EASU[] = "#define FSR_GL_EASU 1\n";
static const char DEFINE_RCAS[] = "#define FSR_GL_RCAS 1\n";
static const char DEFINE_GATHER[] = "#define FSR_GL_GATHER 1\n";
static const char DEFINE_LITE[] = "#define FSR_GL_LITE 1\n";

enum easu_sampling
{
    EASU_SAMPLING_GATHER,
    EASU_SAMPLING_FETCH,
};

struct shader_sources
{
    const char *strings[MAX_SHADER_SOURCES];
    GLsizei count;
};

struct easu_constants
{
    float con[EASU_CONSTANT_COUNT][4];
};

static pthread_mutex_t upscaler_texture_mutex = PTHREAD_MUTEX_INITIALIZER;

static BOOL is_upscaler( enum fs_hack_upscaler_type type )
{
    switch (type)
    {
    case FS_HACK_UPSCALER_BLIT: return FALSE;
    case FS_HACK_UPSCALER_FSR: return TRUE;
    case FS_HACK_UPSCALER_FSR_LITE: return TRUE;
    case FS_HACK_UPSCALER_NIS: return FALSE;
    case FS_HACK_UPSCALER_SGSR: return FALSE;
    }
    return FALSE;
}

static BOOL is_lite( enum fs_hack_upscaler_type type )
{
    return type == FS_HACK_UPSCALER_FSR_LITE;
}

static const char *sampling_version( enum easu_sampling sampling )
{
    switch (sampling)
    {
    case EASU_SAMPLING_GATHER: return GLSL_VERSION_GATHER;
    case EASU_SAMPLING_FETCH: return GLSL_VERSION_FETCH;
    }
    return GLSL_VERSION_FETCH;
}

static const char *sampling_name( enum easu_sampling sampling )
{
    switch (sampling)
    {
    case EASU_SAMPLING_GATHER: return "gather";
    case EASU_SAMPLING_FETCH: return "fetch";
    }
    return "";
}

static void add_source( struct shader_sources *sources, const char *string )
{
    if (sources->count < MAX_SHADER_SOURCES) sources->strings[sources->count++] = string;
}

static struct shader_sources easu_sources( enum easu_sampling sampling, BOOL lite )
{
    struct shader_sources sources = {0};

    add_source( &sources, sampling_version( sampling ) );
    add_source( &sources, DEFINE_EASU );
    if (sampling == EASU_SAMPLING_GATHER) add_source( &sources, DEFINE_GATHER );
    if (lite) add_source( &sources, DEFINE_LITE );
    add_source( &sources, fsr_gl_glsl );
    add_source( &sources, fsr_gl_easu_glsl );
    return sources;
}

static struct shader_sources rcas_sources(void)
{
    struct shader_sources sources = {0};

    add_source( &sources, GLSL_VERSION_FETCH );
    add_source( &sources, DEFINE_RCAS );
    add_source( &sources, fsr_gl_glsl );
    add_source( &sources, fsr_gl_rcas_glsl );
    return sources;
}

static GLuint compile_shader( const struct opengl_funcs *funcs, GLenum type, const struct shader_sources *sources,
                              BOOL may_fail )
{
    char log[SHADER_LOG_SIZE];
    GLint compiled;
    GLuint shader;

    if (!(shader = funcs->p_glCreateShader( type )))
    {
        ERR( "glCreateShader failed\n" );
        return 0;
    }

    funcs->p_glShaderSource( shader, sources->count, sources->strings, NULL );
    funcs->p_glCompileShader( shader );
    funcs->p_glGetShaderiv( shader, GL_COMPILE_STATUS, &compiled );
    if (compiled) return shader;

    funcs->p_glGetShaderInfoLog( shader, sizeof(log), NULL, log );
    if (may_fail) TRACE( "Compiling upscaler shader failed: %s\n", debugstr_a(log) );
    else ERR( "Compiling upscaler shader failed: %s\n", debugstr_a(log) );
    funcs->p_glDeleteShader( shader );
    return 0;
}

static GLuint link_program( const struct opengl_funcs *funcs, GLuint vertex, GLuint fragment )
{
    char log[SHADER_LOG_SIZE];
    GLuint program;
    GLint linked;

    if (!(program = funcs->p_glCreateProgram()))
    {
        ERR( "glCreateProgram failed\n" );
        funcs->p_glDeleteShader( fragment );
        funcs->p_glDeleteShader( vertex );
        return 0;
    }

    funcs->p_glAttachShader( program, vertex );
    funcs->p_glAttachShader( program, fragment );
    funcs->p_glLinkProgram( program );
    funcs->p_glDeleteShader( fragment );
    funcs->p_glDeleteShader( vertex );
    funcs->p_glGetProgramiv( program, GL_LINK_STATUS, &linked );
    if (linked) return program;

    funcs->p_glGetProgramInfoLog( program, sizeof(log), NULL, log );
    ERR( "Linking upscaler program failed: %s\n", debugstr_a(log) );
    funcs->p_glDeleteProgram( program );
    return 0;
}

static GLuint create_program( const struct opengl_funcs *funcs, const char *version,
                              const struct shader_sources *fragment_sources, BOOL may_fail )
{
    struct shader_sources vertex_sources = { .strings = { version, gl_vert_glsl }, .count = 2 };
    GLuint vertex, fragment;

    if (!(vertex = compile_shader( funcs, GL_VERTEX_SHADER, &vertex_sources, may_fail ))) return 0;
    if (!(fragment = compile_shader( funcs, GL_FRAGMENT_SHADER, fragment_sources, may_fail )))
    {
        funcs->p_glDeleteShader( vertex );
        return 0;
    }
    return link_program( funcs, vertex, fragment );
}

static GLuint create_easu_program( const struct opengl_funcs *funcs, BOOL lite )
{
    static const enum easu_sampling samplings[] = { EASU_SAMPLING_GATHER, EASU_SAMPLING_FETCH };
    GLuint program;
    UINT i;

    for (i = 0; i < ARRAY_SIZE(samplings); ++i)
    {
        struct shader_sources sources = easu_sources( samplings[i], lite );
        BOOL may_fail = samplings[i] == EASU_SAMPLING_GATHER;

        if (!(program = create_program( funcs, sampling_version( samplings[i] ), &sources, may_fail ))) continue;
        WARN( "Using %s OpenGL FSR%s shaders\n", sampling_name( samplings[i] ), lite ? " lite" : "" );
        return program;
    }

    return 0;
}

static GLuint create_rcas_program( const struct opengl_funcs *funcs )
{
    struct shader_sources sources = rcas_sources();

    return create_program( funcs, GLSL_VERSION_FETCH, &sources, FALSE );
}

static BOOL set_texture_unit( const struct opengl_funcs *funcs, GLuint program )
{
    GLint location;

    if ((location = funcs->p_glGetUniformLocation( program, "tex" )) < 0) return FALSE;
    funcs->p_glUseProgram( program );
    funcs->p_glUniform1i( location, TEXTURE_UNIT_INDEX );
    return TRUE;
}

static BOOL create_objects( const struct opengl_funcs *funcs, struct wgl_upscaler *upscaler, BOOL lite )
{
    GLuint ramp_index;

    if (!(upscaler->easu_program = create_easu_program( funcs, lite ))) return FALSE;
    if (!(upscaler->rcas_program = create_rcas_program( funcs ))) return FALSE;
    if (!set_texture_unit( funcs, upscaler->easu_program )) return FALSE;
    if (!set_texture_unit( funcs, upscaler->rcas_program )) return FALSE;
    if ((upscaler->easu_constants = funcs->p_glGetUniformLocation( upscaler->easu_program, "con" )) < 0) return FALSE;
    if ((upscaler->rcas_sharpness = funcs->p_glGetUniformLocation( upscaler->rcas_program, "sharpness" )) < 0)
        return FALSE;
    if ((ramp_index = funcs->p_glGetUniformBlockIndex( upscaler->rcas_program, "ramp" )) == GL_INVALID_INDEX)
        return FALSE;
    funcs->p_glUniformBlockBinding( upscaler->rcas_program, ramp_index, RAMP_BINDING );

    funcs->p_glCreateFramebuffers( 1, &upscaler->framebuffer );
    if (!upscaler->framebuffer) return FALSE;
    funcs->p_glNamedFramebufferDrawBuffer( upscaler->framebuffer, GL_COLOR_ATTACHMENT0 );
    return TRUE;
}

static void destroy_objects( const struct opengl_funcs *funcs, struct wgl_upscaler *upscaler )
{
    if (upscaler->framebuffer) funcs->p_glDeleteFramebuffers( 1, &upscaler->framebuffer );
    if (upscaler->rcas_program) funcs->p_glDeleteProgram( upscaler->rcas_program );
    if (upscaler->easu_program) funcs->p_glDeleteProgram( upscaler->easu_program );
}

static BOOL init_upscaler( const struct opengl_funcs *funcs, struct wgl_upscaler *upscaler,
                           const struct fs_hack_upscaler_options *options )
{
    if (upscaler->failed) return FALSE;
    if (upscaler->easu_program) return TRUE;
    if (create_objects( funcs, upscaler, is_lite( options->type ) )) return TRUE;

    ERR( "Creating the OpenGL upscaler failed, using bilinear scaling\n" );
    destroy_objects( funcs, upscaler );
    *upscaler = (struct wgl_upscaler){ .failed = TRUE };
    return FALSE;
}

static void resize_texture( const struct opengl_funcs *funcs, GLuint name, GLsizei width, GLsizei height )
{
    GLint unpack_buffer;

    funcs->p_glGetIntegerv( GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer );
    funcs->p_glBindBuffer( GL_PIXEL_UNPACK_BUFFER, 0 );
    funcs->p_glBindTexture( GL_TEXTURE_2D, name );
    funcs->p_glTexImage2D( GL_TEXTURE_2D, 0, UPSCALER_TEXTURE_FORMAT, width, height, 0, GL_RGBA,
                           GL_UNSIGNED_INT_2_10_10_10_REV, NULL );
    funcs->p_glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0 );
    funcs->p_glBindBuffer( GL_PIXEL_UNPACK_BUFFER, unpack_buffer );
}

static void prepare_texture( const struct opengl_funcs *funcs, const struct wgl_context *context, SIZE size )
{
    struct wgl_context_share *share = context->share;

    pthread_mutex_lock( &upscaler_texture_mutex );
    if (share->upscaler_width != size.cx || share->upscaler_height != size.cy)
    {
        resize_texture( funcs, share->upscaler_texture, size.cx, size.cy );
        share->upscaler_width = size.cx;
        share->upscaler_height = size.cy;
    }
    pthread_mutex_unlock( &upscaler_texture_mutex );
}

static BOOL prepare_framebuffer( const struct opengl_funcs *funcs, struct wgl_context *context )
{
    struct wgl_upscaler *upscaler = &context->upscaler;
    GLuint texture = context->share->upscaler_texture;
    GLenum status;

    if (upscaler->framebuffer_texture == texture) return TRUE;

    funcs->p_glNamedFramebufferTexture( upscaler->framebuffer, GL_COLOR_ATTACHMENT0, texture, 0 );
    if ((status = funcs->p_glCheckNamedFramebufferStatus( upscaler->framebuffer, GL_DRAW_FRAMEBUFFER ))
        != GL_FRAMEBUFFER_COMPLETE)
    {
        ERR( "Upscaler framebuffer is incomplete: %#x, using bilinear scaling\n", status );
        upscaler->failed = TRUE;
        return FALSE;
    }

    upscaler->framebuffer_texture = texture;
    return TRUE;
}

static struct easu_constants make_easu_constants( SIZE src, SIZE dst )
{
    float scale_x = src.cx * (1.0f / dst.cx);
    float scale_y = src.cy * (1.0f / dst.cy);
    float texel_x = 1.0f / src.cx;
    float texel_y = 1.0f / src.cy;

    return (struct easu_constants)
    {
        .con =
        {
            { scale_x, scale_y, TEXEL_CENTER * scale_x - TEXEL_CENTER, TEXEL_CENTER * scale_y - TEXEL_CENTER },
            { texel_x, texel_y, EASU_GATHER_OFFSETS[0][0] * texel_x, EASU_GATHER_OFFSETS[0][1] * texel_y },
            {
                EASU_GATHER_OFFSETS[1][0] * texel_x, EASU_GATHER_OFFSETS[1][1] * texel_y,
                EASU_GATHER_OFFSETS[2][0] * texel_x, EASU_GATHER_OFFSETS[2][1] * texel_y,
            },
            { EASU_GATHER_OFFSETS[3][0] * texel_x, EASU_GATHER_OFFSETS[3][1] * texel_y, 0.0f, 0.0f },
        },
    };
}

static float make_rcas_sharpness( int sharpness )
{
    return exp2f( -sharpness / SHARPNESS_UNITS_PER_STOP );
}

static void set_source_sampling( const struct opengl_funcs *funcs )
{
    funcs->p_glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
    funcs->p_glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
    funcs->p_glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
    funcs->p_glTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
}

static void draw_easu( const struct opengl_funcs *funcs, const struct wgl_upscaler *upscaler, GLuint texture,
                       SIZE src, SIZE dst )
{
    struct easu_constants constants = make_easu_constants( src, dst );

    funcs->p_glBindFramebuffer( GL_DRAW_FRAMEBUFFER, upscaler->framebuffer );
    funcs->p_glUseProgram( upscaler->easu_program );
    funcs->p_glUniform4fv( upscaler->easu_constants, EASU_CONSTANT_COUNT, &constants.con[0][0] );
    funcs->p_glBindTexture( GL_TEXTURE_2D, texture );
    set_source_sampling( funcs );
    funcs->p_glDrawArrays( GL_TRIANGLE_STRIP, 0, FULLSCREEN_STRIP_VERTEX_COUNT );
    funcs->p_glBindFramebuffer( GL_DRAW_FRAMEBUFFER, 0 );
}

static void draw_rcas( const struct opengl_funcs *funcs, const struct wgl_upscaler *upscaler, GLuint texture,
                       int sharpness )
{
    funcs->p_glUseProgram( upscaler->rcas_program );
    funcs->p_glUniform1f( upscaler->rcas_sharpness, make_rcas_sharpness( sharpness ) );
    funcs->p_glBindTexture( GL_TEXTURE_2D, texture );
    funcs->p_glDrawArrays( GL_TRIANGLE_STRIP, 0, FULLSCREEN_STRIP_VERTEX_COUNT );
}

static BOOL restore_gamma_draw( const struct opengl_funcs *funcs, const struct wgl_context *context, GLuint texture )
{
    funcs->p_glUseProgram( context->gamma_program );
    funcs->p_glBindTexture( GL_TEXTURE_2D, texture );
    return FALSE;
}

BOOL fs_hack_gl_upscaler_enabled(void)
{
    return is_upscaler( fs_hack_get_upscaler_options()->type );
}

BOOL fs_hack_gl_upscaler_draw( const struct opengl_funcs *funcs, struct wgl_context *context, GLuint texture,
                               SIZE src, SIZE dst )
{
    const struct fs_hack_upscaler_options *options = fs_hack_get_upscaler_options();
    struct wgl_upscaler *upscaler = &context->upscaler;
    GLuint rcas_input = texture;

    if (src.cx <= 0 || src.cy <= 0 || dst.cx <= 0 || dst.cy <= 0) return FALSE;
    if (!context->gamma_ramp || !context->share->upscaler_texture || upscaler->failed) return FALSE;
    if (!init_upscaler( funcs, upscaler, options )) return restore_gamma_draw( funcs, context, texture );

    if (src.cx != dst.cx || src.cy != dst.cy)
    {
        prepare_texture( funcs, context, dst );
        if (!prepare_framebuffer( funcs, context )) return restore_gamma_draw( funcs, context, texture );
        draw_easu( funcs, upscaler, texture, src, dst );
        rcas_input = context->share->upscaler_texture;
    }

    draw_rcas( funcs, upscaler, rcas_input, options->sharpness );
    return TRUE;
}
