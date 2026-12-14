#pragma once

#include <stddef.h>
#include <fs.h>

/* Enqueue an entire packet to a retained pipe write end without blocking.
 * Returns 0 or a negative Linux errno. The caller must hold a live fs_file
 * reference for the entire call. -EAGAIN means that no bytes were written;
 * callers must arrange a retry rather than treating it as a closed pipe.
 * This function does not deliver SIGPIPE. */
int kernel_pipe_write_packet(struct fs_file *file, const void *data, size_t length);
