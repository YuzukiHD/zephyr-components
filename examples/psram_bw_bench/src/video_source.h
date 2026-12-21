/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef VIDEO_SOURCE_H_
#define VIDEO_SOURCE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/fs/fs.h>
#include <zephyr/mp4.h>

enum video_src_kind {
	VSRC_NONE = 0,
	VSRC_MP4,
	VSRC_RAW_H264,
};

struct video_source {
	enum video_src_kind kind;
	struct fs_file_t file;
	bool file_open;
	uint64_t file_size;

	/* Optional RAM preload buffer (holds entire file if <= preload_cap) */
	uint8_t *preload_buf;
	size_t preload_size;

	/* MP4 state */
	struct mp4 mp4;
	struct mp4_iter it;
	uint8_t annexb_head[512];
	size_t annexb_head_len;
	int nal_len_size;
	uint8_t *raw_buf;
	size_t raw_cap;
	uint8_t *ab_buf;
	size_t ab_cap;
	bool first_sample;

	/* Raw H.264 streaming state */
	uint8_t *h264_chunk;
	size_t h264_cap;
	size_t h264_len;
	size_t h264_pos;
	uint64_t h264_file_off;

	/* Metadata */
	uint16_t width;
	uint16_t height;
};

int video_source_open(struct video_source *vs, const char *path, bool preload);
void video_source_close(struct video_source *vs);
int video_source_rewind(struct video_source *vs);

/**
 * Fetch next Annex-B access unit / NAL chunk into *out_ptr / *out_len.
 * Automatically rewinds at EOF when loop == true.
 * Returns 0 on data, -ENODATA on EOF (if !loop), or negative errno.
 */
int video_source_next(struct video_source *vs, const uint8_t **out_ptr, size_t *out_len,
		      int64_t *out_pts, bool loop);

#endif /* VIDEO_SOURCE_H_ */
