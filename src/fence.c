/* Implicit-sync commit gating.
 *
 * A client may commit a dmabuf whose GPU rendering is still in flight. Using
 * that buffer straight away makes the next output commit inherit the client's
 * render fence: the composite (or the direct-scanout page-flip) waits for the
 * client's GPU work, and the cursor plane update in the same commit waits with
 * it. A busy client (a browser repainting a 4K window on activation) then
 * stalls the cursor on every output it touches.
 *
 * Instead, each dmabuf commit is held as a cached surface state until its
 * buffer is ready. The buffer's implicit write fences are exported as a
 * sync_file (DMA_BUF_IOCTL_EXPORT_SYNC_FILE) and watched on the event loop;
 * when the fence signals, the cached state is released and applied. Until
 * then the surface keeps showing its previous, finished buffer. A buffer that
 * is already idle at commit time is applied immediately, with no lock.
 *
 * Kernels without the export ioctl fall back to polling the dmabuf fd itself,
 * which reports readable once its write fences have signalled.
 */
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/dma-buf.h>

#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>

#include "honey.h"

/* Per-surface tracker: lives as long as the wlr_surface. */
struct honey_surface_sync {
	struct wlr_surface *surface;
	struct wl_event_loop *event_loop;
	struct wl_list waits; /* honey_fence_wait.link */

	struct wl_listener client_commit;
	struct wl_listener destroy;
};

/* One held commit waiting on one buffer plane's fence. */
struct honey_fence_wait {
	struct honey_surface_sync *sync;
	struct wl_list link;
	uint32_t seq; /* cached-state sequence returned by the lock */
	int fd;
	struct wl_event_source *source;
};

/* ------------------------------------------------------------------- fences */

/* A pollable fd that becomes readable once the plane's pending GPU writes are
 * done, or -1 on failure. */
static int plane_fence_fd (int dmabuf_fd) {
#ifdef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
	struct dma_buf_export_sync_file export = {
		.flags = DMA_BUF_SYNC_READ,
		.fd = -1,
	};
	if (ioctl(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &export) == 0)
		return export.fd;
#endif
	return fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 0);
}

static bool fence_signalled (int fd) {
	struct pollfd poll_fd = { .fd = fd, .events = POLLIN };
	return poll(&poll_fd, 1, 0) != 0; /* ready, or an error: don't hold */
}

/* ------------------------------------------------------------------- waits */

static void wait_destroy (struct honey_fence_wait *wait) {
	wl_event_source_remove(wait->source);
	close(wait->fd);
	wl_list_remove(&wait->link);
	free(wait);
}

static int wait_ready (
	int fd,
	uint32_t mask,
	void *data
) {
	struct honey_fence_wait *wait = data;
	struct wlr_surface *surface = wait->sync->surface;
	uint32_t seq = wait->seq;

	/* Free first: applying the state may run arbitrary commit handlers. */
	wait_destroy(wait);
	wlr_surface_unlock_cached(surface, seq);
	return 0;
}

static void hold_until_ready (
	struct honey_surface_sync *sync,
	int fence_fd
) {
	struct honey_fence_wait *wait = calloc(1, sizeof *wait);
	if (!wait) {
		close(fence_fd);
		return;
	}
	wait->source = wl_event_loop_add_fd(sync->event_loop, fence_fd, WL_EVENT_READABLE,
			wait_ready, wait);
	if (!wait->source) {
		close(fence_fd);
		free(wait);
		return;
	}
	wait->sync = sync;
	wait->fd = fence_fd;
	wait->seq = wlr_surface_lock_pending(sync->surface);
	wl_list_insert(&sync->waits, &wait->link);
}

/* ---------------------------------------------------------------- listeners */

static void surface_client_commit (
	struct wl_listener *listener,
	void *data
) {
	struct honey_surface_sync *sync =
		wl_container_of(listener, sync, client_commit);
	struct wlr_surface_state *pending = &sync->surface->pending;

	if (!(pending->committed & WLR_SURFACE_STATE_BUFFER) || !pending->buffer)
		return;
	struct wlr_dmabuf_attributes attributes;
	if (!wlr_buffer_get_dmabuf(pending->buffer, &attributes))
		return; /* shm and single-pixel buffers are CPU-ready */

	for (int plane = 0; plane < attributes.n_planes; plane++) {
		int fence_fd = plane_fence_fd(attributes.fd[plane]);
		if (fence_fd < 0)
			continue;
		if (fence_signalled(fence_fd)) {
			close(fence_fd);
			continue;
		}
		hold_until_ready(sync, fence_fd);
	}
}

static void surface_destroy (
	struct wl_listener *listener,
	void *data
) {
	struct honey_surface_sync *sync = wl_container_of(listener, sync, destroy);

	/* The surface's cached states die with it; no unlock needed. */
	struct honey_fence_wait *wait, *tmp;
	wl_list_for_each_safe(wait, tmp, &sync->waits, link)
		wait_destroy(wait);
	wl_list_remove(&sync->client_commit.link);
	wl_list_remove(&sync->destroy.link);
	free(sync);
}

static void new_surface (
	struct wl_listener *listener,
	void *data
) {
	struct honey_server *server =
		wl_container_of(listener, server, new_surface);
	struct wlr_surface *surface = data;

	struct honey_surface_sync *sync = calloc(1, sizeof *sync);
	if (!sync)
		return;
	sync->surface = surface;
	sync->event_loop = server->event_loop;
	wl_list_init(&sync->waits);

	sync->client_commit.notify = surface_client_commit;
	wl_signal_add(&surface->events.client_commit, &sync->client_commit);
	sync->destroy.notify = surface_destroy;
	wl_signal_add(&surface->events.destroy, &sync->destroy);
}

/* -------------------------------------------------------------------- setup */

void honey_fence_setup (struct honey_server *server) {
	server->new_surface.notify = new_surface;
	wl_signal_add(&server->compositor->events.new_surface,
			&server->new_surface);
}
