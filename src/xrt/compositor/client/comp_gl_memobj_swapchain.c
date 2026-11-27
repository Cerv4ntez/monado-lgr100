// Copyright 2019-2022, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  OpenGL client side glue to compositor implementation.
 * @author Jakob Bornecrantz <jakob@collabora.com>
 * @ingroup comp_client
 */

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdlib.h>

#include <xrt/xrt_config_have.h>
#include <xrt/xrt_handles.h>

#include "util/u_misc.h"
#include "util/u_logging.h"

#include <inttypes.h>

#include "ogl/ogl_api.h"
#include "ogl/ogl_helpers.h"

#include "client/comp_gl_client.h"
#include "client/comp_gl_memobj_swapchain.h"


/*!
 * Down-cast helper.
 * @private @memberof client_gl_memobj_swapchain
 */
static inline struct client_gl_memobj_swapchain *
client_gl_memobj_swapchain(struct xrt_swapchain *xsc)
{
	return (struct client_gl_memobj_swapchain *)xsc;
}


/*
 *
 * Swapchain functions.
 *
 */

static void
client_gl_memobj_swapchain_destroy(struct xrt_swapchain *xsc)
{
	struct client_gl_memobj_swapchain *sc = client_gl_memobj_swapchain(xsc);

	uint32_t image_count = sc->base.base.base.image_count;

	struct client_gl_compositor *c = sc->base.gl_compositor;
	enum xrt_result xret = client_gl_compositor_context_begin(&c->base.base, CLIENT_GL_CONTEXT_REASON_OTHER);

	if (image_count > 0) {
		if (xret == XRT_SUCCESS) {
			glDeleteTextures(image_count, &sc->base.base.images[0]);
			if (sc->staged) {
				for (uint32_t i = 0; i < image_count; i++) {
					glDeleteTextures(sc->layer_count, &sc->shadow[i][0]);
				}
			}
			if (!sc->local_only) {
				glDeleteMemoryObjectsEXT(image_count, &sc->memory[0]);
			}
		}

		U_ZERO_ARRAY(sc->base.base.images);
		U_ZERO_ARRAY(sc->memory);
		sc->base.base.base.image_count = 0;
	}

	if (xret == XRT_SUCCESS) {
		client_gl_compositor_context_end(&c->base.base, CLIENT_GL_CONTEXT_REASON_OTHER);
	}

	// Drop our reference, does NULL checking.
	xrt_swapchain_reference((struct xrt_swapchain **)&sc->base.xscn, NULL);

	free(sc);
}

XRT_MAYBE_UNUSED static bool
client_gl_memobj_swapchain_import(GLuint memory, size_t size, xrt_graphics_buffer_handle_t handle)
{
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD)
	glImportMemoryFdEXT(memory, size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, handle);
	return true;
#elif defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	glImportMemoryWin32HandleEXT(memory, size, GL_HANDLE_TYPE_OPAQUE_WIN32_EXT, handle);
	return true;
#else
	(void)memory;
	(void)size;
	(void)handle;
	return false;
#endif
}

/*
 *
 * Cross-GPU.
 *
 */

static bool
gl_format_is_depth(uint32_t format)
{
	switch (format) {
	case GL_DEPTH_COMPONENT16:
	case GL_DEPTH_COMPONENT32F:
	case GL_DEPTH24_STENCIL8:
	case GL_DEPTH32F_STENCIL8: return true;
	default: return false;
	}
}

//! Bytes per texel of the colour formats we can copy, 0 otherwise.
static uint32_t
gl_staged_texel_size(uint32_t format)
{
	switch (format) {
	case GL_SRGB8_ALPHA8:
	case GL_RGBA8:
	case GL_RGB10_A2: return 4;
	case GL_RGBA16:
	case GL_RGBA16F: return 8;
	default: return 0;
	}
}

static void
create_local_texture(GLuint tex_target, const struct xrt_swapchain_create_info *info, GLuint tex)
{
	glBindTexture(tex_target, tex);
	if (info->array_size == 1) {
		glTexStorage2D(tex_target, info->mip_count, (GLenum)info->format, info->width, info->height);
	} else {
		glTexStorage3D(tex_target, info->mip_count, (GLenum)info->format, info->width, info->height,
		               info->array_size);
	}
}

static xrt_result_t
client_gl_memobj_swapchain_release_image(struct xrt_swapchain *xsc, uint32_t index)
{
	struct client_gl_memobj_swapchain *sc = client_gl_memobj_swapchain(xsc);
	struct client_gl_compositor *c = sc->base.gl_compositor;

	if (sc->staged) {
		xrt_result_t xret = client_gl_compositor_context_begin(&c->base.base, CLIENT_GL_CONTEXT_REASON_OTHER);
		if (xret == XRT_SUCCESS) {
			const struct xrt_swapchain_gl *xscgl = &sc->base.base;
			for (uint32_t l = 0; l < sc->layer_count; l++) {
				glCopyImageSubData(xscgl->images[index], sc->base.tex_target, 0, 0, 0, (GLint)l, //
				                   sc->shadow[index][l], GL_TEXTURE_2D, 0, 0, 0, 0,             //
				                   (GLsizei)sc->width, (GLsizei)sc->height, 1);
			}
			glFlush();
			client_gl_compositor_context_end(&c->base.base, CLIENT_GL_CONTEXT_REASON_OTHER);
		}
	}

	// Pipe down call into native swapchain.
	return xrt_swapchain_release_image(&sc->base.xscn->base, index);
}

struct xrt_swapchain *
client_gl_memobj_swapchain_create(struct xrt_compositor *xc,
                                  const struct xrt_swapchain_create_info *info,
                                  struct xrt_swapchain_native *xscn,
                                  struct client_gl_swapchain **out_cglsc)
{
	struct client_gl_compositor *c = client_gl_compositor(xc);
	(void)c;

#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_FD) || defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_WIN32_HANDLE)
	if (xscn == NULL) {
		return NULL;
	}

	GLuint binding_enum = 0;
	GLuint tex_target = 0;
	ogl_texture_target_for_swapchain_info(info, &tex_target, &binding_enum);
	struct xrt_swapchain *native_xsc = &xscn->base;

	struct client_gl_memobj_swapchain *sc = U_TYPED_CALLOC(struct client_gl_memobj_swapchain);
	sc->base.base.base.destroy = client_gl_memobj_swapchain_destroy;
	sc->base.base.base.reference.count = 1;
	sc->base.base.base.image_count =
	    native_xsc->image_count; // Fetch the number of images from the native swapchain.
	sc->base.xscn = xscn;
	sc->base.tex_target = tex_target;

	sc->base.gl_compositor = c;

	struct xrt_swapchain_gl *xscgl = &sc->base.base;
	glGenTextures(native_xsc->image_count, xscgl->images);

	/*
	 * Client on another GPU than the compositor: render to local textures.
	 * Colour layers get copied into the shared linear memory through one
	 * linear 2D texture per layer; the driver picks that texture's row
	 * pitch itself, so only go ahead if the compositor's pitch is the one
	 * single layer linear textures get (row bytes aligned to 256, the
	 * same on the AMD drivers we know).
	 */
	const struct xrt_image_native *n0 = &xscn->images[0];
	if (n0->cross_gpu) {
		uint32_t texel = gl_staged_texel_size(info->format);
		uint64_t expect_pitch = ((uint64_t)info->width * texel + 255) & ~(uint64_t)255;
		if (gl_format_is_depth(info->format)) {
			sc->local_only = true;
		} else if (n0->is_linear && texel != 0 && info->mip_count == 1 && info->face_count == 1 &&
		           info->array_size <= CLIENT_GL_MAX_STAGED_LAYERS && n0->linear_row_pitch == expect_pitch &&
		           (info->array_size == 1 || n0->linear_layer_pitch != 0)) {
			sc->staged = true;
		} else {
			U_LOG_W("Cross-GPU GL swapchain (format 0x%x, %u layers, row pitch %" PRIu64
			        ") can't be copied, its image will likely be garbled",
			        info->format, info->array_size, n0->linear_row_pitch);
		}
		if (sc->staged || sc->local_only) {
			U_LOG_I("Cross-GPU GL swapchain %ux%u x%u (format 0x%x): rendering locally%s", info->width,
			        info->height, info->array_size, info->format,
			        sc->staged ? ", copying layers out" : ", not shared (compositor doesn't read it)");
		}
	}

	if (sc->local_only) {
		for (uint32_t i = 0; i < native_xsc->image_count; i++) {
			create_local_texture(tex_target, info, xscgl->images[i]);
		}
		*out_cglsc = &sc->base;
		return &sc->base.base.base;
	}

	if (sc->staged) {
		sc->layer_count = info->array_size;
		sc->width = info->width;
		sc->height = info->height;
		sc->base.base.base.release_image = client_gl_memobj_swapchain_release_image;
	}

	glCreateMemoryObjectsEXT(native_xsc->image_count, &sc->memory[0]);
	for (uint32_t i = 0; i < native_xsc->image_count; i++) {
		if (sc->staged) {
			// Several textures at offsets in one memory object, so not a dedicated one.
			GLint dedicated = GL_FALSE;
			glMemoryObjectParameterivEXT(sc->memory[i], GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
			if (!client_gl_memobj_swapchain_import(sc->memory[i], xscn->images[i].size,
			                                       xscn->images[i].handle)) {
				continue;
			}
			xscn->images[i].handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;

			create_local_texture(tex_target, info, xscgl->images[i]);

			glGenTextures(sc->layer_count, &sc->shadow[i][0]);
			for (uint32_t l = 0; l < sc->layer_count; l++) {
				glBindTexture(GL_TEXTURE_2D, sc->shadow[i][l]);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_LINEAR_TILING_EXT);
				glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, (GLenum)info->format, info->width, info->height,
				                     sc->memory[i], l * xscn->images[i].linear_layer_pitch);
			}
			continue;
		}

		glBindTexture(tex_target, xscgl->images[i]);

		GLint dedicated = xscn->images[i].use_dedicated_allocation ? GL_TRUE : GL_FALSE;
		glMemoryObjectParameterivEXT(sc->memory[i], GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);

		if (!client_gl_memobj_swapchain_import(sc->memory[i], xscn->images[i].size, xscn->images[i].handle)) {
			continue;
		}

		// We have consumed this now, make sure it's not freed again.
		xscn->images[i].handle = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;

		// Must match the exporter's layout (cross-GPU images are linear).
		if (xscn->images[i].is_linear) {
			glTexParameteri(tex_target, GL_TEXTURE_TILING_EXT, GL_LINEAR_TILING_EXT);
		}

		if (info->array_size == 1) {
			glTexStorageMem2DEXT(tex_target, info->mip_count, (GLuint)info->format, info->width,
			                     info->height, sc->memory[i], 0);
		} else {
			glTexStorageMem3DEXT(tex_target, info->mip_count, (GLuint)info->format, info->width,
			                     info->height, info->array_size, sc->memory[i], 0);
		}
	}

	*out_cglsc = &sc->base;
	return &sc->base.base.base;
#else

	// silence unused function warning
	(void)client_gl_memobj_swapchain_destroy;
	return NULL;
#endif
}
