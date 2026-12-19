/*
===========================================================================
Copyright (C) 2026 Smokin' Guns

This file is part of Smokin' Guns.

Smokin' Guns is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Smokin' Guns is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Smokin' Guns; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
/*
 * tr_postprocess.c -- shader based gamma and overbright for the GL1 renderer
 *
 * Quake 3 brightens its lightmaps by rendering them at half (or quarter)
 * intensity and then boosting the whole screen with the video card's
 * hardware gamma ramp. Hardware gamma is unreliable today: it is ignored in
 * windowed mode, on Wayland, over remote desktop and by many drivers, and
 * when it is missing the engine silently falls back to darker lighting.
 *
 * Instead we render the frame into an offscreen framebuffer and apply the
 * exact same gamma/overbright ramp with a tiny fragment shader when copying
 * it to the window. The result looks identical on every machine and in
 * windowed mode, and the framebuffer also gives us multisampling.
 */

#include "tr_local.h"


qboolean	pp_active;		// currently rendering into our framebuffer

static GLuint	pp_resolveFbo, pp_resolveTex;
static GLuint	pp_msaaFbo, pp_msaaColor;
static GLuint	pp_depthRb;
static GLuint	pp_lutTex;
static GLuint	pp_program;
static GLint	pp_uScene, pp_uLut;
static int		pp_width, pp_height, pp_samples;
static qboolean	pp_lutDirty = qtrue;

static const char *pp_vertexShader =
	"#version 110\n"
	"varying vec2 v_uv;\n"
	"void main() {\n"
	"	v_uv = gl_MultiTexCoord0.xy;\n"
	"	gl_Position = gl_Vertex;\n"
	"}\n";

// The LUT is 256 texels wide; sample texel centers so 0 maps to entry 0
// and 1 maps to entry 255 exactly, with linear filtering in between.
static const char *pp_fragmentShader =
	"#version 110\n"
	"uniform sampler2D u_scene;\n"
	"uniform sampler2D u_lut;\n"
	"varying vec2 v_uv;\n"
	"float ramp(float c) {\n"
	"	return texture2D(u_lut, vec2(c * (255.0 / 256.0) + (0.5 / 256.0), 0.5)).r;\n"
	"}\n"
	"void main() {\n"
	"	vec3 c = texture2D(u_scene, v_uv).rgb;\n"
	"	gl_FragColor = vec4(ramp(c.r), ramp(c.g), ramp(c.b), 1.0);\n"
	"}\n";

static GLuint PP_CompileShader( GLenum type, const char *src ) {
	GLuint shader = qglCreateShader( type );
	GLint status = 0;

	qglShaderSource( shader, 1, &src, NULL );
	qglCompileShader( shader );
	qglGetShaderiv( shader, GL_COMPILE_STATUS, &status );
	if ( !status ) {
		char log[1024];
		qglGetShaderInfoLog( shader, sizeof( log ), NULL, log );
		ri.Printf( PRINT_WARNING, "Post process shader failed to compile:\n%s\n", log );
		qglDeleteShader( shader );
		return 0;
	}
	return shader;
}

static qboolean PP_CreateProgram( void ) {
	GLuint vs, fs;
	GLint status = 0;

	vs = PP_CompileShader( GL_VERTEX_SHADER, pp_vertexShader );
	fs = PP_CompileShader( GL_FRAGMENT_SHADER, pp_fragmentShader );
	if ( !vs || !fs ) {
		return qfalse;
	}

	pp_program = qglCreateProgram();
	qglAttachShader( pp_program, vs );
	qglAttachShader( pp_program, fs );
	qglLinkProgram( pp_program );
	qglDeleteShader( vs );
	qglDeleteShader( fs );

	qglGetProgramiv( pp_program, GL_LINK_STATUS, &status );
	if ( !status ) {
		char log[1024];
		qglGetProgramInfoLog( pp_program, sizeof( log ), NULL, log );
		ri.Printf( PRINT_WARNING, "Post process shader failed to link:\n%s\n", log );
		qglDeleteProgram( pp_program );
		pp_program = 0;
		return qfalse;
	}

	pp_uScene = qglGetUniformLocation( pp_program, "u_scene" );
	pp_uLut = qglGetUniformLocation( pp_program, "u_lut" );
	return qtrue;
}

static void PP_DeleteFramebuffers( void ) {
	if ( pp_resolveFbo ) qglDeleteFramebuffers( 1, &pp_resolveFbo );
	if ( pp_msaaFbo ) qglDeleteFramebuffers( 1, &pp_msaaFbo );
	if ( pp_resolveTex ) qglDeleteTextures( 1, &pp_resolveTex );
	if ( pp_msaaColor ) qglDeleteRenderbuffers( 1, &pp_msaaColor );
	if ( pp_depthRb ) qglDeleteRenderbuffers( 1, &pp_depthRb );
	pp_resolveFbo = pp_msaaFbo = pp_resolveTex = pp_msaaColor = pp_depthRb = 0;
	pp_width = pp_height = 0;
}

static GLenum pp_colorFormat = GL_RGBA16;

static qboolean PP_CreateFramebuffers( int width, int height ) {
	GLint maxSamples = 0;
	int samples = r_ext_multisample->integer;
	GLenum colorFormat = pp_colorFormat;

	PP_DeleteFramebuffers();

	if ( samples > 0 ) {
		qglGetIntegerv( GL_MAX_SAMPLES, &maxSamples );
		if ( samples > maxSamples ) {
			samples = maxSamples;
		}
	}
	if ( samples < 2 ) {
		samples = 0;
	}

	// scene texture: 16 bit unsigned normalized so the overbright boost in
	// the final pass doesn't band dark areas, while still clamping blends to
	// [0,1] exactly like the old 8 bit window framebuffer did
	qglGenTextures( 1, &pp_resolveTex );
	qglBindTexture( GL_TEXTURE_2D, pp_resolveTex );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	qglTexImage2D( GL_TEXTURE_2D, 0, colorFormat, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL );
	qglBindTexture( GL_TEXTURE_2D, 0 );
	glState.currenttextures[glState.currenttmu] = 0;

	qglGenRenderbuffers( 1, &pp_depthRb );
	qglBindRenderbuffer( GL_RENDERBUFFER, pp_depthRb );
	if ( samples ) {
		qglRenderbufferStorageMultisample( GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, width, height );
	} else {
		qglRenderbufferStorage( GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height );
	}

	qglGenFramebuffers( 1, &pp_resolveFbo );
	qglBindFramebuffer( GL_FRAMEBUFFER, pp_resolveFbo );
	qglFramebufferTexture2D( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pp_resolveTex, 0 );
	if ( !samples ) {
		qglFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, pp_depthRb );
	}
	if ( qglCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE ) {
		qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
		PP_DeleteFramebuffers();
		if ( pp_colorFormat != GL_RGBA8 ) {
			// some older drivers can't render to 16 bit textures
			pp_colorFormat = GL_RGBA8;
			return PP_CreateFramebuffers( width, height );
		}
		ri.Printf( PRINT_WARNING, "Post process framebuffer incomplete\n" );
		return qfalse;
	}

	if ( samples ) {
		qglGenRenderbuffers( 1, &pp_msaaColor );
		qglBindRenderbuffer( GL_RENDERBUFFER, pp_msaaColor );
		qglRenderbufferStorageMultisample( GL_RENDERBUFFER, samples, colorFormat, width, height );

		qglGenFramebuffers( 1, &pp_msaaFbo );
		qglBindFramebuffer( GL_FRAMEBUFFER, pp_msaaFbo );
		qglFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, pp_msaaColor );
		qglFramebufferRenderbuffer( GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, pp_depthRb );
		if ( qglCheckFramebufferStatus( GL_FRAMEBUFFER ) != GL_FRAMEBUFFER_COMPLETE ) {
			ri.Printf( PRINT_WARNING, "Multisampled framebuffer incomplete, disabling MSAA\n" );
			qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
			qglDeleteFramebuffers( 1, &pp_msaaFbo );
			qglDeleteRenderbuffers( 1, &pp_msaaColor );
			pp_msaaFbo = pp_msaaColor = 0;
			// rebuild without MSAA so the depth buffer is single sampled
			ri.Cvar_Set( "r_ext_multisample", "0" );
			return PP_CreateFramebuffers( width, height );
		}
	}

	qglBindRenderbuffer( GL_RENDERBUFFER, 0 );
	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );

	pp_width = width;
	pp_height = height;
	pp_samples = samples;

	ri.Printf( PRINT_ALL, "Post process framebuffer %dx%d, %d samples\n", width, height, samples );
	return qtrue;
}

static void PP_UploadLut( void ) {
	byte	lut[256][4];
	int		i;

	for ( i = 0; i < 256; i++ ) {
		lut[i][0] = lut[i][1] = lut[i][2] = R_GammaTableEntry( i );
		lut[i][3] = 255;
	}

	if ( !pp_lutTex ) {
		qglGenTextures( 1, &pp_lutTex );
	}
	qglBindTexture( GL_TEXTURE_2D, pp_lutTex );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE );
	qglTexParameteri( GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE );
	qglTexImage2D( GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, lut );
	qglBindTexture( GL_TEXTURE_2D, 0 );
	glState.currenttextures[glState.currenttmu] = 0;

	pp_lutDirty = qfalse;
}

/*
=============
R_PostProcessInit

Called once the GL context exists, before images are loaded (so that
R_SetColorMappings knows whether hardware gamma will be emulated).
=============
*/
void R_PostProcessInit( void ) {
	pp_active = qfalse;

	if ( !r_postProcess->integer || !glimpPostProcessProcs ) {
		if ( r_postProcess->integer ) {
			ri.Printf( PRINT_ALL, "Post processing unavailable (needs OpenGL 3.0), using hardware gamma\n" );
		}
		return;
	}

	if ( !PP_CreateProgram() ) {
		return;
	}

	if ( !PP_CreateFramebuffers( glConfig.vidWidth, glConfig.vidHeight ) ) {
		qglDeleteProgram( pp_program );
		pp_program = 0;
		return;
	}

	pp_lutDirty = qtrue;
	pp_active = qtrue;

	// we emulate the gamma ramp, so the rest of the renderer should behave
	// as if hardware gamma is available (no gamma baked into textures,
	// overbright lighting enabled)
	glConfig.deviceSupportsGamma = qtrue;

	R_PostProcessBindScene();
	ri.Printf( PRINT_ALL, "Using shader gamma (r_postProcess 1)\n" );
}

void R_PostProcessShutdown( void ) {
	if ( !glimpPostProcessProcs ) {
		return;
	}
	if ( qglBindFramebuffer ) {
		qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
	}
	PP_DeleteFramebuffers();
	if ( pp_lutTex ) {
		qglDeleteTextures( 1, &pp_lutTex );
		pp_lutTex = 0;
	}
	if ( pp_program ) {
		qglDeleteProgram( pp_program );
		pp_program = 0;
	}
	pp_active = qfalse;
}

/*
=============
R_PostProcessGammaChanged

The gamma table was rebuilt (r_gamma or overbright changed).
=============
*/
void R_PostProcessGammaChanged( void ) {
	pp_lutDirty = qtrue;
}

/*
=============
R_PostProcessBindScene

Make the offscreen scene framebuffer the render target.
=============
*/
void R_PostProcessBindScene( void ) {
	if ( !pp_active ) {
		return;
	}

	// follow window size changes
	if ( pp_width != glConfig.vidWidth || pp_height != glConfig.vidHeight ) {
		if ( !PP_CreateFramebuffers( glConfig.vidWidth, glConfig.vidHeight ) ) {
			pp_active = qfalse;
			return;
		}
	}

	qglBindFramebuffer( GL_FRAMEBUFFER, pp_msaaFbo ? pp_msaaFbo : pp_resolveFbo );
	qglDrawBuffer( GL_COLOR_ATTACHMENT0 );
	qglReadBuffer( GL_COLOR_ATTACHMENT0 );
}

/*
=============
R_PostProcessResolve

Resolve multisampling so the scene texture (and screenshots) can be read.
Leaves the single sampled scene framebuffer bound for reading.
=============
*/
void R_PostProcessResolve( void ) {
	if ( !pp_active ) {
		return;
	}
	if ( pp_msaaFbo ) {
		qglBindFramebuffer( GL_READ_FRAMEBUFFER, pp_msaaFbo );
		qglBindFramebuffer( GL_DRAW_FRAMEBUFFER, pp_resolveFbo );
		qglBlitFramebuffer( 0, 0, pp_width, pp_height, 0, 0, pp_width, pp_height, GL_COLOR_BUFFER_BIT, GL_NEAREST );
		qglBindFramebuffer( GL_FRAMEBUFFER, pp_resolveFbo );
	}
}

/*
=============
R_PostProcessReadBegin / R_PostProcessReadEnd

Screenshots and video capture read pixels from the resolved scene.
=============
*/
void R_PostProcessReadBegin( void ) {
	if ( !pp_active ) {
		return;
	}
	R_PostProcessResolve();
	qglBindFramebuffer( GL_READ_FRAMEBUFFER, pp_resolveFbo );
	qglReadBuffer( GL_COLOR_ATTACHMENT0 );
}

void R_PostProcessReadEnd( void ) {
	if ( !pp_active ) {
		return;
	}
	R_PostProcessBindScene();
}

/*
=============
R_PostProcessFinish

Draw the scene to the window through the gamma ramp. Called right before
the buffer swap.
=============
*/
void R_PostProcessFinish( void ) {
	if ( !pp_active ) {
		return;
	}

	if ( pp_lutDirty ) {
		PP_UploadLut();
	}

	R_PostProcessResolve();

	qglBindFramebuffer( GL_FRAMEBUFFER, 0 );
	qglDrawBuffer( GL_BACK );
	qglViewport( 0, 0, glConfig.vidWidth, glConfig.vidHeight );
	qglScissor( 0, 0, glConfig.vidWidth, glConfig.vidHeight );

	GL_State( GLS_DEPTHTEST_DISABLE );
	GL_Cull( CT_TWO_SIDED );
	qglDisable( GL_FOG );

	// unit 1: gamma ramp, unit 0: scene
	if ( qglActiveTextureARB ) {
		GL_SelectTexture( 1 );
		qglBindTexture( GL_TEXTURE_2D, pp_lutTex );
		glState.currenttextures[1] = 0;
		GL_SelectTexture( 0 );
	}
	qglBindTexture( GL_TEXTURE_2D, pp_resolveTex );
	glState.currenttextures[0] = 0;

	qglUseProgram( pp_program );
	qglUniform1i( pp_uScene, 0 );
	qglUniform1i( pp_uLut, 1 );

	qglMatrixMode( GL_PROJECTION );
	qglPushMatrix();
	qglLoadIdentity();
	qglMatrixMode( GL_MODELVIEW );
	qglPushMatrix();
	qglLoadIdentity();

	qglBegin( GL_QUADS );
	qglTexCoord2f( 0, 0 ); qglVertex2f( -1, -1 );
	qglTexCoord2f( 1, 0 ); qglVertex2f(  1, -1 );
	qglTexCoord2f( 1, 1 ); qglVertex2f(  1,  1 );
	qglTexCoord2f( 0, 1 ); qglVertex2f( -1,  1 );
	qglEnd();

	qglMatrixMode( GL_PROJECTION );
	qglPopMatrix();
	qglMatrixMode( GL_MODELVIEW );
	qglPopMatrix();

	qglUseProgram( 0 );

	if ( qglActiveTextureARB ) {
		GL_SelectTexture( 1 );
		qglBindTexture( GL_TEXTURE_2D, 0 );
		GL_SelectTexture( 0 );
	}
	qglBindTexture( GL_TEXTURE_2D, 0 );
}

/*
=============
R_PostProcessEndFrame

After the swap, start rendering the next frame into the scene buffer.
=============
*/
void R_PostProcessEndFrame( void ) {
	R_PostProcessBindScene();
}
