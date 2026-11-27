// Copyright 2019, Collabora, Ltd.
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Wayland direct mode code.
 * @author Drew DeVault <sir@cmpwn.com>
 * @author Lubosz Sarnecki <lubosz.sarnecki@collabora.com>
 * @author Simon Zeni <simon@bl4ckb0ne.ca>
 * @ingroup comp
 */

#include <errno.h>
#include <linux/input.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>

#include "drm-lease-v1-client-protocol.h"
#include "xrt/xrt_compiler.h"
#include "main/comp_window.h"
#include "main/comp_window_direct.h"
#include "util/u_debug.h"
#include "util/u_time.h"
#include "os/os_time.h"

#ifndef VK_EXT_acquire_drm_display
#error "Wayland direct requires the Vulkan extension VK_EXT_acquire_drm_display"
#endif

DEBUG_GET_ONCE_OPTION(requested_connector, "XRT_COMPOSITOR_WAYLAND_CONNECTOR", NULL)
DEBUG_GET_ONCE_NUM_OPTION(connector_wait_s, "XRT_COMPOSITOR_WAYLAND_CONNECTOR_WAIT", 10)
/*
 * Only use lease devices that are this DRM node (any path to it, for example
 * /dev/dri/by-path/pci-0000:08:00.0-card). Some compositors offer a connector
 * through the lease devices of several GPUs, only one of them can lease it.
 */
DEBUG_GET_ONCE_OPTION(requested_drm_device, "XRT_COMPOSITOR_WAYLAND_DRM_DEVICE", NULL)

struct direct_wayland_lease
{
	struct comp_window_direct_wayland *w;

	int leased_fd;
	bool finished;
	//! leased_fd was handed to vkAcquireDrmDisplayEXT, which now owns (and closes) it.
	bool acquired;
	struct wp_drm_lease_v1 *lease;
};

struct direct_wayland_lease_connector
{
	struct comp_window_direct_wayland *w;

	uint32_t id;
	//! All properties have been sent.
	bool done;
	//! The compositor no longer offers this connector object for leasing.
	bool withdrawn;
	char *name, *description;
	struct wp_drm_lease_connector_v1 *connector;
	struct direct_wayland_lease_device *dev;
	struct direct_wayland_lease_connector *next;
};

struct direct_wayland_lease_device
{
	struct comp_window_direct_wayland *w;

	int drm_fd;
	char *path;
	bool done;
	struct wp_drm_lease_device_v1 *device;
	struct direct_wayland_lease_connector *connectors;
	struct direct_wayland_lease_device *next;
};

struct comp_window_direct_wayland
{
	struct comp_target_swapchain base;

	struct wl_display *display;
	struct direct_wayland_lease_device *devices;
	struct direct_wayland_lease *lease;

	// The device and connector to use
	struct direct_wayland_lease_device *selected_device;
	struct direct_wayland_lease_connector *selected_connector;

	VkDisplayKHR vk_display;

	/*
	 * Recovery from losing the display. Some HMDs (the LG R100) briefly
	 * drop hotplug while resetting their display bridge and then give up
	 * if no video arrives within a few seconds. The compositor revokes the
	 * lease when the connector disappears, so we tear everything down and
	 * lease the connector again as soon as it is offered again.
	 */

	//! Name of the leased connector, to find it again after it was lost.
	char *connector_name;
	//! Path of the DRM device the connector belongs to.
	char *device_path;
	//! The display was lost (lease revoked or surface lost), tear down at the next check.
	bool lost;
	//! Swapchain, surface, display and lease are gone, waiting to re-acquire.
	bool torn_down;
	int64_t lost_at_ns;
	int64_t last_attempt_ns;

	//! The comp_target_swapchain functions that we wrap to detect a lost surface.
	VkResult (*swapchain_acquire)(struct comp_target *ct, uint32_t *out_index);
	VkResult (*swapchain_present)(struct comp_target *ct,
	                              VkQueue queue,
	                              uint32_t index,
	                              uint64_t timeline_semaphore_value,
	                              int64_t desired_present_time_ns,
	                              int64_t present_slop_ns);
};

static void
direct_wayland_lease_device_destroy(struct direct_wayland_lease_device *dev)
{
	struct direct_wayland_lease_connector *conn = dev->connectors, *next_conn;
	while (conn) {
		next_conn = conn->next;

		wp_drm_lease_connector_v1_destroy(conn->connector);

		free(conn->name);
		free(conn->description);
		free(conn);

		conn = next_conn;
	}

	wp_drm_lease_device_v1_destroy(dev->device);
	close(dev->drm_fd);

	free(dev->path);
	free(dev);
}

static void
comp_window_direct_wayland_destroy(struct comp_target *w)
{
	struct comp_window_direct_wayland *w_wayland = (struct comp_window_direct_wayland *)w;

	comp_target_swapchain_cleanup(&w_wayland->base);

	struct direct_wayland_lease_device *dev = w_wayland->devices, *next_dev;
	while (dev) {
		next_dev = dev->next;
		direct_wayland_lease_device_destroy(dev);
		dev = next_dev;
	}

	if (w_wayland->lease) {
		// Once acquired the fd belongs to the Vulkan driver.
		if (!w_wayland->lease->acquired && w_wayland->lease->leased_fd >= 0) {
			close(w_wayland->lease->leased_fd);
		}
		if (w_wayland->lease->lease) {
			wp_drm_lease_v1_destroy(w_wayland->lease->lease);
			// The display (and with it the leased fd) is released later with
			// the Vulkan instance, make sure the compositor revoked first.
			if (w_wayland->display) {
				wl_display_roundtrip(w_wayland->display);
			}
		}
		free(w_wayland->lease);
	}

	if (w_wayland->display) {
		wl_display_disconnect(w_wayland->display);
	}
	free(w_wayland->connector_name);
	free(w_wayland->device_path);
	free(w_wayland);
}

static inline struct vk_bundle *
get_vk(struct comp_window_direct_wayland *cww)
{
	return &cww->base.base.c->base.vk;
}

static void
_lease_fd(void *data, struct wp_drm_lease_v1 *wp_drm_lease_v1, int32_t leased_fd)
{
	struct direct_wayland_lease *lease = data;
	COMP_INFO(lease->w->base.base.c, "Lease granted");

	lease->leased_fd = leased_fd;
}

static void
_lease_finished(void *data, struct wp_drm_lease_v1 *wp_drm_lease_v1)
{
	struct direct_wayland_lease *lease = data;

	// An acquired fd belongs to the Vulkan driver, vkReleaseDisplayEXT closes it.
	if (lease->leased_fd >= 0 && !lease->acquired) {
		close(lease->leased_fd);
		lease->leased_fd = -1;
	}

	lease->finished = true;

	struct comp_window_direct_wayland *w = lease->w;
	if (lease == w->lease && lease->acquired) {
		COMP_WARN(w->base.base.c, "Lease was revoked while in use (display lost?), will try to lease again");
		w->lost = true;
	} else {
		COMP_DEBUG(w->base.base.c, "Lease has been closed");
	}
}

static const struct wp_drm_lease_v1_listener lease_listener = {
    .lease_fd = _lease_fd,
    .finished = _lease_finished,
};

static VkResult
comp_window_direct_wayland_create_surface(struct comp_window_direct_wayland *w,
                                          VkSurfaceKHR *surface,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t mode_query_attempts)
{
	struct vk_bundle *vk = get_vk(w);
	w->vk_display = VK_NULL_HANDLE;
	VkResult ret = VK_ERROR_INCOMPATIBLE_DISPLAY_KHR;

	if (w->selected_device == NULL || w->selected_connector == NULL || w->lease == NULL) {
		COMP_ERROR(w->base.base.c, "Connector was disconnected before it could be acquired");
		return VK_ERROR_INITIALIZATION_FAILED;
	}

	ret = vk->vkGetDrmDisplayEXT(vk->physical_device, w->selected_device->drm_fd, w->selected_connector->id,
	                             &w->vk_display);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(w->base.base.c, "vkGetDrmDisplayEXT failed: %s", vk_result_string(ret));
		return ret;
	}

	ret = vk->vkAcquireDrmDisplayEXT(vk->physical_device, w->lease->leased_fd, w->vk_display);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(w->base.base.c, "vkAcquireDrmDisplayEXT failed: %s", vk_result_string(ret));
		return ret;
	}
	// The driver now owns the leased fd and closes it in vkReleaseDisplayEXT.
	w->lease->acquired = true;

	ret = comp_window_direct_create_surface_attempts(&w->base, w->vk_display, width, height, mode_query_attempts);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(w->base.base.c, "Failed to create surface: %s", vk_result_string(ret));
	}

	return ret;
}

static bool
comp_window_direct_wayland_init_swapchain(struct comp_target *w, uint32_t width, uint32_t height)
{
	struct comp_window_direct_wayland *w_wayland = (struct comp_window_direct_wayland *)w;
	VkResult ret;

	// At startup there is nothing to fall back to, give the display up to a second.
	ret = comp_window_direct_wayland_create_surface(w_wayland, &w_wayland->base.surface.handle, width, height, 10);
	if (ret != VK_SUCCESS) {
		COMP_ERROR(w->c, "Failed to create surface!");
		return false;
	}

	struct comp_target_swapchain *cts = (struct comp_target_swapchain *)w_wayland;
	cts->display = w_wayland->vk_display;

	return true;
}

static void
comp_window_direct_wayland_flush(struct comp_target *w)
{
	struct comp_window_direct_wayland *w_wayland = (struct comp_window_direct_wayland *)w;

	while (wl_display_prepare_read(w_wayland->display) != 0)
		wl_display_dispatch_pending(w_wayland->display);

	if (wl_display_flush(w_wayland->display) < 0 && errno != EAGAIN) {
		wl_display_cancel_read(w_wayland->display);
		return;
	}

	struct pollfd fds[] = {
	    {
	        .fd = wl_display_get_fd(w_wayland->display),
	        .events = POLLIN,
	    },
	};

	if (poll(fds, 1, 0) > 0) {
		wl_display_read_events(w_wayland->display);
		wl_display_dispatch_pending(w_wayland->display);
	} else {
		wl_display_cancel_read(w_wayland->display);
	}
}

static void
_lease_connector_name(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1, const char *name)
{
	struct direct_wayland_lease_connector *conn = data;
	conn->name = strdup(name);
}

static void
_lease_connector_description(void *data,
                             struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1,
                             const char *description)
{
	struct direct_wayland_lease_connector *conn = data;
	if (conn->description) {
		free(conn->description);
	}
	conn->description = strdup(description);
}

static void
_lease_connector_connector_id(void *data,
                              struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1,
                              uint32_t connector_id)
{
	struct direct_wayland_lease_connector *conn = data;
	conn->id = connector_id;
}

static void
_lease_connector_done(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1)
{
	struct direct_wayland_lease_connector *conn = data;
	conn->done = true;
	COMP_INFO(conn->w->base.base.c, "[%s] connector %s (%s) id: %d", conn->dev->path, conn->name, conn->description,
	          conn->id);
}

static void
_lease_connector_withdrawn(void *data, struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1)
{
	struct direct_wayland_lease_connector *conn = data;
	struct comp_window_direct_wayland *w = conn->w;
	COMP_INFO(w->base.base.c, "Connector %s has been withdrawn by the compositor", conn->name);

	// A connector is also withdrawn once we have leased it, that's expected.
	conn->withdrawn = true;
	if (conn == w->selected_connector && (w->lease == NULL || w->lease->lease == NULL)) {
		w->selected_connector = NULL;
	}
}

static const struct wp_drm_lease_connector_v1_listener lease_connector_listener = {
    .name = _lease_connector_name,
    .description = _lease_connector_description,
    .connector_id = _lease_connector_connector_id,
    .done = _lease_connector_done,
    .withdrawn = _lease_connector_withdrawn,
};

static void
_drm_lease_device_drm_fd(void *data, struct wp_drm_lease_device_v1 *drm_lease_device, int fd)
{
	struct direct_wayland_lease_device *dev = data;
	dev->drm_fd = fd;
	dev->path = drmGetDeviceNameFromFd2(fd);
	COMP_INFO(dev->w->base.base.c, "Available DRM lease device: %s", dev->path);
}

static void
_drm_lease_device_connector(void *data,
                            struct wp_drm_lease_device_v1 *wp_drm_lease_device_v1,
                            struct wp_drm_lease_connector_v1 *wp_drm_lease_connector_v1)
{
	struct direct_wayland_lease_device *dev = data;

	struct direct_wayland_lease_connector *conn = calloc(1, sizeof(struct direct_wayland_lease_connector));
	conn->connector = wp_drm_lease_connector_v1;
	conn->dev = dev;
	conn->w = dev->w;
	wp_drm_lease_connector_v1_add_listener(conn->connector, &lease_connector_listener, conn);

	conn->next = dev->connectors;
	dev->connectors = conn;
}

static void
_drm_lease_device_done(void *data, struct wp_drm_lease_device_v1 *wp_drm_lease_device_v1)
{
	struct direct_wayland_lease_device *dev = data;
	dev->done = true;
}

static void
_drm_lease_device_released(void *data, struct wp_drm_lease_device_v1 *wp_drm_lease_device_v1)
{
	struct direct_wayland_lease_device *dev = data;
	COMP_ERROR(dev->w->base.base.c, "Releasing lease device %s", dev->path);
	if (dev == dev->w->selected_device) {
		dev->w->selected_device = NULL;
		dev->w->selected_connector = NULL;
	}
	direct_wayland_lease_device_destroy(dev);
}

static const struct wp_drm_lease_device_v1_listener drm_lease_device_listener = {
    .drm_fd = _drm_lease_device_drm_fd,
    .connector = _drm_lease_device_connector,
    .done = _drm_lease_device_done,
    .released = _drm_lease_device_released,
};

static void
_registry_global_remove_cb(void *data, struct wl_registry *registry, uint32_t name)
{}

static void
_registry_global_cb(void *data, struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
	struct comp_window_direct_wayland *w = data;
	if (strcmp(interface, wp_drm_lease_device_v1_interface.name) == 0) {
		struct direct_wayland_lease_device *dev = calloc(1, sizeof(struct direct_wayland_lease_device));
		dev->device = (struct wp_drm_lease_device_v1 *)wl_registry_bind(registry, name,
		                                                                &wp_drm_lease_device_v1_interface, 1);
		dev->w = w;
		dev->drm_fd = -1;
		wp_drm_lease_device_v1_add_listener(dev->device, &drm_lease_device_listener, dev);

		dev->next = w->devices;
		w->devices = dev;
	}
}

static const struct wl_registry_listener registry_listener = {
    .global = _registry_global_cb,
    .global_remove = _registry_global_remove_cb,
};

// Does this lease device match XRT_COMPOSITOR_WAYLAND_DRM_DEVICE (if set)?
static bool
device_is_allowed(struct direct_wayland_lease_device *dev)
{
	const char *want = debug_get_option_requested_drm_device();
	if (want == NULL) {
		return true;
	}
	if (dev->path == NULL) {
		return false;
	}

	char *a = realpath(want, NULL);
	char *b = realpath(dev->path, NULL);
	bool same = a != NULL && b != NULL && strcmp(a, b) == 0;
	free(a);
	free(b);
	return same;
}

// Request a lease for the selected connector, the fd arrives later in _lease_fd.
static bool
submit_lease_request(struct comp_window_direct_wayland *w)
{
	struct wp_drm_lease_request_v1 *request =
	    wp_drm_lease_device_v1_create_lease_request(w->selected_device->device);
	if (!request) {
		COMP_ERROR(w->base.base.c, "Failed to create lease request");
		return false;
	}

	wp_drm_lease_request_v1_request_connector(request, w->selected_connector->connector);

	struct direct_wayland_lease *lease = calloc(1, sizeof(struct direct_wayland_lease));
	lease->w = w;
	lease->leased_fd = -1;
	lease->finished = false;
	lease->acquired = false;
	lease->lease = wp_drm_lease_request_v1_submit(request);

	w->lease = lease;

	wp_drm_lease_v1_add_listener(lease->lease, &lease_listener, lease);

	return true;
}

// Find the connector matching name, return the first available if no match
static bool
get_named_connector_or_first(struct comp_window_direct_wayland *w, const char *name)
{
	struct direct_wayland_lease_device *dev = w->devices;
	struct direct_wayland_lease_connector *conn = NULL;

	while (dev) {
		if (!dev->done) {
			wl_display_dispatch(w->display);
			continue;
		}
		if (dev->connectors && device_is_allowed(dev)) {
			/* Use the first connector available as default */
			if (!w->selected_connector) {
				for (conn = dev->connectors; conn; conn = conn->next) {
					if (!conn->withdrawn) {
						w->selected_device = dev;
						w->selected_connector = conn;
						break;
					}
				}
				if (!name && w->selected_connector) {
					return false;
				}
			}

			// If no connector is chosen, we're done.
			conn = dev->connectors;
			while (name && conn) {
				if (!conn->withdrawn && conn->name && !strcmp(name, conn->name)) {
					w->selected_device = dev;
					w->selected_connector = conn;
					return true;
				}
				conn = conn->next;
			}
		}
		dev = dev->next;
	}
	return false;
}

static bool
comp_window_direct_wayland_init(struct comp_target *w)
{
	struct comp_window_direct_wayland *w_wayland = (struct comp_window_direct_wayland *)w;

	w_wayland->display = wl_display_connect(NULL);
	if (!w_wayland->display) {
		COMP_ERROR(w->c, "Failed to connect to Wayland display");
		return false;
	}

	struct wl_registry *registry = wl_display_get_registry(w_wayland->display);
	wl_registry_add_listener(registry, &registry_listener, w_wayland);
	wl_display_roundtrip(w_wayland->display);
	wl_registry_destroy(registry);

	if (!w_wayland->devices) {
		COMP_ERROR(w->c, "Compositor is missing drm-lease support");
		return false;
	}

	const char *requested_connector = debug_get_option_requested_connector();
	if (requested_connector) {
		COMP_INFO(w->c, "Requesting connector %s", requested_connector);
	} else {
		COMP_INFO(w->c, "No connector was chosen, will use first available connector");
	}

	bool found = get_named_connector_or_first(w_wayland, requested_connector);

	// The connector may be briefly unavailable (another lease holder just
	// released it, or the display is still coming up), give it a moment.
	int64_t wait_until_ns = os_monotonic_get_ns() + (int64_t)debug_get_num_option_connector_wait_s() * U_TIME_1S_IN_NS;
	while ((!w_wayland->selected_connector || (requested_connector && !found)) &&
	       os_monotonic_get_ns() < wait_until_ns) {
		struct pollfd pfd = {.fd = wl_display_get_fd(w_wayland->display), .events = POLLIN};
		wl_display_flush(w_wayland->display);
		if (wl_display_prepare_read(w_wayland->display) != 0) {
			wl_display_dispatch_pending(w_wayland->display);
		} else if (poll(&pfd, 1, 100) > 0) {
			wl_display_read_events(w_wayland->display);
			wl_display_dispatch_pending(w_wayland->display);
		} else {
			wl_display_cancel_read(w_wayland->display);
		}
		found = get_named_connector_or_first(w_wayland, requested_connector);
	}

	if (!w_wayland->selected_connector) {
		COMP_INFO(w->c, "Found no connectors available for direct mode");
		return false;
	}

	// Inform when chosen connector was not found
	if (requested_connector && !found) {
		COMP_WARN(w->c, "Could not find requested connector %s, selected first available connector %s",
		          requested_connector, w_wayland->selected_connector->name);
	}

	COMP_INFO(w->c, "Using DRM node %s", w_wayland->selected_device->path);
	COMP_INFO(w->c, "Connector id %d %s (%s)", w_wayland->selected_connector->id,
	          w_wayland->selected_connector->name, w_wayland->selected_connector->description);

	// Remember what we leased so we can find it again if the display is lost.
	free(w_wayland->connector_name);
	free(w_wayland->device_path);
	w_wayland->connector_name = strdup(w_wayland->selected_connector->name);
	w_wayland->device_path = strdup(w_wayland->selected_device->path);

	if (!submit_lease_request(w_wayland)) {
		return false;
	}

	struct direct_wayland_lease *lease = w_wayland->lease;
	while (lease->leased_fd < 0 && !lease->finished) {
		if (wl_display_dispatch(w_wayland->display) == -1) {
			COMP_ERROR(w->c, "wl_display roundtrip failed");
			return false;
		}
	}

	if (lease->finished) {
		COMP_ERROR(w->c, "Failed to lease connector");
		return false;
	}

	return true;
}

/*
 *
 * Recovery after the display was lost.
 *
 */

/*!
 * Give the lease and the display back.
 *
 * Order matters: the compositor must have processed the lease destroy request
 * (roundtrip) before the leased fd is closed. Closing the fd (which
 * vkReleaseDisplayEXT does for an acquired display) ends the lease in the
 * kernel, the compositor's revoke then fails with ENOENT and mutter 51
 * crashes on that error path.
 */
static void
release_lease(struct comp_window_direct_wayland *w)
{
	struct vk_bundle *vk = get_vk(w);
	struct direct_wayland_lease *lease = w->lease;

	// Also ends the lease if the compositor hasn't already, later events for it are dropped.
	if (lease != NULL && lease->lease) {
		wp_drm_lease_v1_destroy(lease->lease);
		lease->lease = NULL;
		if (w->display != NULL && wl_display_roundtrip(w->display) < 0) {
			COMP_ERROR(w->base.base.c, "wl_display_roundtrip failed while releasing the lease");
		}
	}

	// Closes the leased fd if the display was acquired from it.
	if (w->vk_display != VK_NULL_HANDLE) {
		vk->vkReleaseDisplayEXT(vk->physical_device, w->vk_display);
		w->vk_display = VK_NULL_HANDLE;
	}

	if (lease == NULL) {
		return;
	}

	// A fd that was never acquired is still ours.
	if (!lease->acquired && lease->leased_fd >= 0) {
		close(lease->leased_fd);
	}

	free(lease);
	w->lease = NULL;
}

static void
direct_wayland_teardown(struct comp_window_direct_wayland *w)
{
	struct vk_bundle *vk = get_vk(w);
	struct comp_target *ct = &w->base.base;

	COMP_WARN(ct->c, "Direct mode display %s lost, releasing it and waiting for it to come back",
	          w->connector_name ? w->connector_name : "?");

	// Make sure the GPU is done with the swapchain images before destroying them.
	vk_queue_lock(vk->main_queue);
	vk->vkQueueWaitIdle(vk->main_queue->queue);
	vk_queue_unlock(vk->main_queue);

	comp_target_swapchain_release_surface(&w->base);

	w->base.display = VK_NULL_HANDLE;

	// Lease destroy + roundtrip first, then vkReleaseDisplayEXT (see release_lease).
	release_lease(w);
	w->selected_connector = NULL;

	w->lost = false;
	w->torn_down = true;
	w->lost_at_ns = os_monotonic_get_ns();
	w->last_attempt_ns = 0;
}

// Find our connector among the ones the compositor currently offers.
static struct direct_wayland_lease_connector *
find_offered_connector(struct comp_window_direct_wayland *w, struct direct_wayland_lease_device **out_dev)
{
	if (w->connector_name == NULL || w->device_path == NULL) {
		return NULL;
	}

	for (struct direct_wayland_lease_device *dev = w->devices; dev != NULL; dev = dev->next) {
		if (dev->path == NULL || strcmp(dev->path, w->device_path) != 0) {
			continue;
		}

		for (struct direct_wayland_lease_connector *conn = dev->connectors; conn != NULL; conn = conn->next) {
			if (!conn->done || conn->withdrawn || conn->name == NULL) {
				continue;
			}
			if (strcmp(conn->name, w->connector_name) == 0) {
				*out_dev = dev;
				return conn;
			}
		}
	}

	return NULL;
}

/*!
 * Non-blocking, called every frame while the display is gone. Returns true
 * once a new surface has been created, the renderer then recreates the
 * swapchain and its renderings by itself.
 */
static bool
direct_wayland_try_reacquire(struct comp_window_direct_wayland *w)
{
	struct comp_target *ct = &w->base.base;

	// Pick up new connector offers and lease events.
	comp_window_direct_wayland_flush(ct);

	int64_t now_ns = os_monotonic_get_ns();

	if (w->lease == NULL) {
		// Don't hammer the compositor.
		if (now_ns - w->last_attempt_ns < 50 * U_TIME_1MS_IN_NS) {
			return false;
		}
		w->last_attempt_ns = now_ns;

		struct direct_wayland_lease_device *dev = NULL;
		struct direct_wayland_lease_connector *conn = find_offered_connector(w, &dev);
		if (conn == NULL) {
			return false;
		}

		COMP_INFO(ct->c, "Connector %s is offered again after %.0f ms, requesting lease", conn->name,
		          (double)(now_ns - w->lost_at_ns) / U_TIME_1MS_IN_NS);

		w->selected_device = dev;
		w->selected_connector = conn;
		if (!submit_lease_request(w)) {
			w->selected_connector = NULL;
		}
		return false;
	}

	if (w->lease->finished) {
		COMP_WARN(ct->c, "Lease request was refused, will retry");
		release_lease(w);
		w->selected_connector = NULL;
		return false;
	}

	if (w->lease->leased_fd < 0) {
		// Still waiting for the compositor.
		return false;
	}

	// The extent is ignored, direct mode always uses the extent of the mode.
	/*
	 * Query the modes only once: the first lease after the display comes
	 * back can be stale and report no modes, a fresh lease is the faster
	 * way out (the headset gives up a few seconds after HPD returns).
	 */
	VkResult ret = comp_window_direct_wayland_create_surface( //
	    w,                                                    //
	    &w->base.surface.handle,                              //
	    ct->c->settings.preferred.width,                      //
	    ct->c->settings.preferred.height,                     //
	    1);                                                   //
	if (ret != VK_SUCCESS) {
		COMP_ERROR(ct->c, "Failed to re-create the direct mode surface, will retry");
		if (!w->lease->acquired) {
			w->vk_display = VK_NULL_HANDLE; // not ours to release
		}
		release_lease(w);
		w->selected_connector = NULL;
		return false;
	}

	w->base.display = w->vk_display;
	w->torn_down = false;

	COMP_INFO(ct->c, "Direct mode display %s re-acquired %.0f ms after it was lost", w->connector_name,
	          (double)(os_monotonic_get_ns() - w->lost_at_ns) / U_TIME_1MS_IN_NS);

	return true;
}

static bool
comp_window_direct_wayland_check_ready(struct comp_target *ct)
{
	struct comp_window_direct_wayland *w = (struct comp_window_direct_wayland *)ct;

	if (w->lost && !w->torn_down) {
		direct_wayland_teardown(w);
	}

	if (w->torn_down && !direct_wayland_try_reacquire(w)) {
		return false;
	}

	return w->base.surface.handle != VK_NULL_HANDLE;
}

static VkResult
comp_window_direct_wayland_acquire(struct comp_target *ct, uint32_t *out_index)
{
	struct comp_window_direct_wayland *w = (struct comp_window_direct_wayland *)ct;

	VkResult ret = w->swapchain_acquire(ct, out_index);
	if (ret == VK_ERROR_SURFACE_LOST_KHR) {
		w->lost = true;
	}
	return ret;
}

static VkResult
comp_window_direct_wayland_present(struct comp_target *ct,
                                   VkQueue queue,
                                   uint32_t index,
                                   uint64_t timeline_semaphore_value,
                                   int64_t desired_present_time_ns,
                                   int64_t present_slop_ns)
{
	struct comp_window_direct_wayland *w = (struct comp_window_direct_wayland *)ct;

	VkResult ret = w->swapchain_present(ct, queue, index, timeline_semaphore_value, desired_present_time_ns,
	                                    present_slop_ns);
	if (ret == VK_ERROR_SURFACE_LOST_KHR) {
		w->lost = true;
	}
	return ret;
}

static void
_update_window_title(struct comp_target *ct, const char *title)
{
	/* Not required in direct mode */
}

struct comp_target *
comp_window_direct_wayland_create(struct comp_compositor *c)
{
	struct comp_window_direct_wayland *w = U_TYPED_CALLOC(struct comp_window_direct_wayland);

	comp_target_swapchain_init_and_set_fnptrs(&w->base, COMP_TARGET_FORCE_FAKE_DISPLAY_TIMING);

	w->base.base.name = "wayland-direct";
	w->base.display = VK_NULL_HANDLE;
	w->base.base.destroy = comp_window_direct_wayland_destroy;
	w->base.base.flush = comp_window_direct_wayland_flush;
	w->base.base.init_pre_vulkan = comp_window_direct_wayland_init;
	w->base.base.init_post_vulkan = comp_window_direct_wayland_init_swapchain;
	w->base.base.set_title = _update_window_title;
	w->base.base.c = c;

	// Wrap to notice a lost display and recover from it.
	w->swapchain_acquire = w->base.base.acquire;
	w->swapchain_present = w->base.base.present;
	w->base.base.acquire = comp_window_direct_wayland_acquire;
	w->base.base.present = comp_window_direct_wayland_present;
	w->base.base.check_ready = comp_window_direct_wayland_check_ready;

	return &w->base.base;
}


/*
 *
 * Factory
 *
 */

static const char *instance_extensions[] = {
    VK_KHR_DISPLAY_EXTENSION_NAME,             //
    VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME,     //
    VK_EXT_DIRECT_MODE_DISPLAY_EXTENSION_NAME, //

#ifdef VK_EXT_acquire_drm_display
    VK_EXT_ACQUIRE_DRM_DISPLAY_EXTENSION_NAME,
#endif
};

static bool
detect(const struct comp_target_factory *ctf, struct comp_compositor *c)
{
	return false;
}

static bool
create_target(const struct comp_target_factory *ctf, struct comp_compositor *c, struct comp_target **out_ct)
{
	struct comp_target *ct = comp_window_direct_wayland_create(c);
	if (ct == NULL) {
		return false;
	}

	*out_ct = ct;

	return true;
}

const struct comp_target_factory comp_target_factory_direct_wayland = {
    .name = "Wayland Direct-Mode",
    .identifier = "direct_wayland",
    .requires_vulkan_for_create = false,
    .is_deferred = false,
    .required_instance_version = 0,
    .required_instance_extensions = instance_extensions,
    .required_instance_extension_count = ARRAY_SIZE(instance_extensions),
    .optional_device_extensions = NULL,
    .optional_device_extension_count = 0,
    .detect = detect,
    .create_target = create_target,
};
