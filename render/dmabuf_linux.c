#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <linux/version.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <wlr/util/log.h>
#include <xf86drm.h>

#include "render/dmabuf.h"

bool dmabuf_check_sync_file_import_export(void) {
	/* Unfortunately there's no better way to check the availability of the
	 * IOCTL than to check the kernel version. See the discussion at:
	 * https://lore.kernel.org/dri-devel/20220601161303.64797-1-contact@emersion.fr/
	 */

	struct utsname utsname = {0};
	if (uname(&utsname) != 0) {
		wlr_log_errno(WLR_ERROR, "uname failed");
		return false;
	}

	if (strcmp(utsname.sysname, "Linux") != 0) {
		return false;
	}

	// Trim release suffix if any, e.g. "-arch1-1"
	for (size_t i = 0; utsname.release[i] != '\0'; i++) {
		char ch = utsname.release[i];
		if ((ch < '0' || ch > '9') && ch != '.') {
			utsname.release[i] = '\0';
			break;
		}
	}

	char *rel = strtok(utsname.release, ".");
	int major = atoi(rel);

	int minor = 0;
	rel = strtok(NULL, ".");
	if (rel != NULL) {
		minor = atoi(rel);
	}

	int patch = 0;
	rel = strtok(NULL, ".");
	if (rel != NULL) {
		patch = atoi(rel);
	}

	return KERNEL_VERSION(major, minor, patch) >= KERNEL_VERSION(5, 20, 0);
}

bool dmabuf_import_sync_file(int dmabuf_fd, uint32_t flags, int sync_file_fd) {
	struct dma_buf_import_sync_file data = {
		.flags = flags,
		.fd = sync_file_fd,
	};
	if (drmIoctl(dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &data) != 0) {
		enum wlr_log_importance importance = errno == ENOTTY ? WLR_DEBUG : WLR_ERROR;
		wlr_log_errno(importance, "drmIoctl(IMPORT_SYNC_FILE) failed");
		return false;
	}
	return true;
}

int dmabuf_export_sync_file(int dmabuf_fd, uint32_t flags) {
	struct dma_buf_export_sync_file data = {
		.flags = flags,
		.fd = -1,
	};
	if (drmIoctl(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &data) != 0) {
		enum wlr_log_importance importance = errno == ENOTTY ? WLR_DEBUG : WLR_ERROR;
		wlr_log_errno(importance, "drmIoctl(EXPORT_SYNC_FILE) failed");
		return -1;
	}
	return data.fd;
}

// A sync_file with more fences than this is reported as unknown.
#define SYNC_FILE_MAX_FENCES 16

static int sync_file_count_pending(int sync_file_fd) {
	struct sync_fence_info fences[SYNC_FILE_MAX_FENCES] = {0};
	struct sync_file_info info = {
		.num_fences = SYNC_FILE_MAX_FENCES,
		.sync_fence_info = (uintptr_t)fences,
	};
	if (drmIoctl(sync_file_fd, SYNC_IOC_FILE_INFO, &info) != 0) {
		return -1;
	}
	int pending = 0;
	for (uint32_t i = 0; i < info.num_fences; i++) {
		pending += fences[i].status == 0;
	}
	return pending;
}

bool sync_file_pending_within(int sync_file_fd, int owner_sync_file_fd) {
	// Merging drops signaled fences and keeps one fence per context.
	struct sync_merge_data merge = {
		.name = "wlroots",
		.fd2 = owner_sync_file_fd,
	};
	if (drmIoctl(sync_file_fd, SYNC_IOC_MERGE, &merge) != 0) {
		return false;
	}
	int merged_pending = sync_file_count_pending(merge.fence);
	close(merge.fence);
	// The owner is counted last. A fence that signals in between can then
	// only turn the answer to false.
	int owner_pending = sync_file_count_pending(owner_sync_file_fd);
	return merged_pending >= 0 && owner_pending >= 0 && merged_pending <= owner_pending;
}
