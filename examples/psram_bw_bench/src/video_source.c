/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "video_source.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#define PRELOAD_MAX_BYTES (3U * 1024U * 1024U)
#define H264_CHUNK_BYTES  (512U * 1024U)

static bool has_ext_ci(const char *path, const char *ext)
{
	size_t plen = strlen(path);
	size_t elen = strlen(ext);

	if (plen < elen) {
		return false;
	}
	const char *p = path + plen - elen;

	for (size_t i = 0; i < elen; i++) {
		if (tolower((unsigned char)p[i]) != tolower((unsigned char)ext[i])) {
			return false;
		}
	}
	return true;
}

static int vs_read_at(struct video_source *vs, uint64_t offset, void *buf, size_t len)
{
	if (offset + len > vs->file_size) {
		return -EIO;
	}
	if (vs->preload_buf && offset + len <= vs->preload_size) {
		memcpy(buf, vs->preload_buf + offset, len);
		return 0;
	}
	int ret = fs_seek(&vs->file, (off_t)offset, FS_SEEK_SET);

	if (ret < 0) {
		return ret;
	}
	uint8_t *dst = buf;
	size_t rem = len;

	while (rem > 0) {
		ssize_t n = fs_read(&vs->file, dst, rem);

		if (n <= 0) {
			return n < 0 ? (int)n : -EIO;
		}
		dst += n;
		rem -= (size_t)n;
	}
	return 0;
}

static int mp4_read_cb(void *ctx, uint64_t offset, void *buf, size_t len)
{
	return vs_read_at((struct video_source *)ctx, offset, buf, len);
}

static int parse_avcc(struct video_source *vs, const uint8_t *e, uint32_t len)
{
	size_t o = 5, w = 0;

	if (len < 7U || e[0] != 1) {
		return -EINVAL;
	}
	vs->nal_len_size = (e[4] & 3) + 1;
	for (int pass = 0; pass < 2; pass++) {
		if (o >= len) {
			return -EINVAL;
		}
		int n = pass == 0 ? (e[o] & 0x1f) : e[o];

		o++;
		for (int i = 0; i < n; i++) {
			if (o + 2 > len) {
				return -EINVAL;
			}
			size_t l = ((size_t)e[o] << 8) | e[o + 1];

			o += 2;
			if (o + l > len || w + 4 + l > sizeof(vs->annexb_head)) {
				return -EINVAL;
			}
			vs->annexb_head[w++] = 0;
			vs->annexb_head[w++] = 0;
			vs->annexb_head[w++] = 0;
			vs->annexb_head[w++] = 1;
			memcpy(vs->annexb_head + w, e + o, l);
			w += l;
			o += l;
		}
	}
	vs->annexb_head_len = w;
	return 0;
}

static size_t avcc_to_annexb(struct video_source *vs, const uint8_t *in, size_t len, uint8_t *out,
			     bool with_head)
{
	size_t w = 0;

	if (with_head && vs->annexb_head_len > 0) {
		memcpy(out, vs->annexb_head, vs->annexb_head_len);
		w = vs->annexb_head_len;
	}
	while (len > (size_t)vs->nal_len_size) {
		size_t l = 0;

		for (int i = 0; i < vs->nal_len_size; i++) {
			l = (l << 8) | *in++;
		}
		len -= (size_t)vs->nal_len_size;
		if (l > len) {
			break;
		}
		out[w++] = 0;
		out[w++] = 0;
		out[w++] = 0;
		out[w++] = 1;
		memcpy(out + w, in, l);
		w += l;
		in += l;
		len -= l;
	}
	return w;
}

int video_source_open(struct video_source *vs, const char *path, bool preload)
{
	struct fs_dirent entry;
	int ret;

	memset(vs, 0, sizeof(*vs));
	fs_file_t_init(&vs->file);

	ret = fs_stat(path, &entry);
	if (ret < 0) {
		printk("[vsrc] fs_stat(%s) failed: %d\n", path, ret);
		return ret;
	}
	if (entry.type != FS_DIR_ENTRY_FILE || entry.size == 0) {
		printk("[vsrc] %s is not a non-empty file\n", path);
		return -EINVAL;
	}
	vs->file_size = entry.size;

	ret = fs_open(&vs->file, path, FS_O_READ);
	if (ret < 0) {
		printk("[vsrc] fs_open(%s) failed: %d\n", path, ret);
		return ret;
	}
	vs->file_open = true;

	if (preload) {
		size_t want = (size_t)MIN((uint64_t)PRELOAD_MAX_BYTES, vs->file_size);

		if (vs->file_size <= PRELOAD_MAX_BYTES) {
			vs->preload_buf = malloc(want);
			if (vs->preload_buf) {
				ret = vs_read_at(vs, 0, vs->preload_buf, want);
				if (ret == 0) {
					vs->preload_size = want;
					printk("[vsrc] preloaded %zu bytes into PSRAM\n", want);
				} else {
					free(vs->preload_buf);
					vs->preload_buf = NULL;
				}
			} else {
				printk("[vsrc] preload malloc(%zu) failed, falling back to SD stream\n",
				       want);
			}
		} else {
			printk("[vsrc] file %u B > %u B preload cap, streaming from SD\n",
			       (uint32_t)vs->file_size, PRELOAD_MAX_BYTES);
		}
	}

	if (has_ext_ci(path, ".mp4") || has_ext_ci(path, ".mov") || has_ext_ci(path, ".m4v")) {
		vs->kind = VSRC_MP4;
		ret = mp4_open(&vs->mp4, mp4_read_cb, vs, vs->file_size);
		if (ret != 0) {
			printk("[vsrc] mp4_open failed: %d\n", ret);
			video_source_close(vs);
			return ret;
		}
		if (vs->mp4.video.codec != MP4_CODEC_H264) {
			printk("[vsrc] MP4 has no H.264 video track\n");
			video_source_close(vs);
			return -ENOTSUP;
		}
		ret = parse_avcc(vs, vs->mp4.video.extra, vs->mp4.video.extra_len);
		if (ret != 0) {
			printk("[vsrc] bad avcC header: %d\n", ret);
			video_source_close(vs);
			return ret;
		}
		vs->width = vs->mp4.video.width;
		vs->height = vs->mp4.video.height;

		size_t max_s = vs->mp4.video.max_sample;

		if (max_s < 4096) {
			max_s = 4096;
		}
		vs->raw_cap = max_s;
		vs->ab_cap = max_s + vs->annexb_head_len + 4096;
		vs->raw_buf = malloc(vs->raw_cap);
		vs->ab_buf = malloc(vs->ab_cap);
		if (!vs->raw_buf || !vs->ab_buf) {
			printk("[vsrc] OOM allocating MP4 sample buffers (%zu + %zu)\n", vs->raw_cap,
			       vs->ab_cap);
			video_source_close(vs);
			return -ENOMEM;
		}
		ret = mp4_iter_init(&vs->mp4.video, &vs->it);
		if (ret != 0) {
			video_source_close(vs);
			return ret;
		}
		vs->first_sample = true;
		printk("[vsrc] MP4 H.264 %ux%u, %u samples, max_sample %u B (%s)\n", vs->width,
		       vs->height, vs->mp4.video.sample_count, vs->mp4.video.max_sample,
		       vs->preload_buf ? "RAM preload" : "SD stream");
		return 0;
	}

	/* Fallback: raw Annex-B H.264 stream */
	vs->kind = VSRC_RAW_H264;
	vs->h264_cap = H264_CHUNK_BYTES;
	vs->h264_chunk = malloc(vs->h264_cap);
	if (!vs->h264_chunk) {
		video_source_close(vs);
		return -ENOMEM;
	}
	vs->h264_file_off = 0;
	vs->h264_len = 0;
	vs->h264_pos = 0;
	printk("[vsrc] raw H.264 %u bytes (%s)\n", (uint32_t)vs->file_size,
	       vs->preload_buf ? "RAM preload" : "SD stream");
	return 0;
}

void video_source_close(struct video_source *vs)
{
	if (vs->kind == VSRC_MP4) {
		mp4_close(&vs->mp4);
	}
	free(vs->raw_buf);
	free(vs->ab_buf);
	free(vs->h264_chunk);
	free(vs->preload_buf);
	if (vs->file_open) {
		fs_close(&vs->file);
	}
	memset(vs, 0, sizeof(*vs));
}

int video_source_rewind(struct video_source *vs)
{
	if (vs->kind == VSRC_MP4) {
		vs->first_sample = true;
		return mp4_iter_init(&vs->mp4.video, &vs->it);
	}
	if (vs->kind == VSRC_RAW_H264) {
		vs->h264_file_off = 0;
		vs->h264_len = 0;
		vs->h264_pos = 0;
		return 0;
	}
	return -EINVAL;
}

/* Match both 3-byte (00 00 01) and 4-byte (00 00 00 01) Annex-B start codes */
static ssize_t find_start_code3(const uint8_t *b, size_t len, size_t from)
{
	for (size_t i = from; i + 2 < len; i++) {
		if (b[i + 2] > 1) {
			i += 2;
		} else if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
			return (ssize_t)i;
		}
	}
	return -1;
}

int video_source_next(struct video_source *vs, const uint8_t **out_ptr, size_t *out_len,
		      int64_t *out_pts, bool loop)
{
	if (vs->kind == VSRC_MP4) {
		struct mp4_sample s;
		int ret = mp4_next(&vs->mp4.video, &vs->it, &s);

		if (ret == -ENODATA) {
			if (!loop) {
				return -ENODATA;
			}
			ret = video_source_rewind(vs);
			if (ret != 0) {
				return ret;
			}
			ret = mp4_next(&vs->mp4.video, &vs->it, &s);
		}
		if (ret != 0) {
			return ret;
		}
		if (s.size > vs->raw_cap) {
			return -ENOMEM;
		}
		ret = vs_read_at(vs, s.offset, vs->raw_buf, s.size);
		if (ret != 0) {
			return ret;
		}
		size_t ab_len = avcc_to_annexb(vs, vs->raw_buf, s.size, vs->ab_buf,
					       vs->first_sample || s.sync);
		vs->first_sample = false;
		*out_ptr = vs->ab_buf;
		*out_len = ab_len;
		if (out_pts) {
			*out_pts = (s.pts - vs->mp4.video.media_start) * 1000000LL /
				   (vs->mp4.video.timescale ? vs->mp4.video.timescale : 1);
		}
		return 0;
	}

	if (vs->kind == VSRC_RAW_H264) {
		while (true) {
			ssize_t s = find_start_code3(vs->h264_chunk, vs->h264_len, vs->h264_pos);
			ssize_t e = (s >= 0) ? find_start_code3(vs->h264_chunk, vs->h264_len,
								(size_t)s + 3)
					     : -1;

			if (s >= 0 && e >= 0) {
				*out_ptr = vs->h264_chunk + s;
				*out_len = (size_t)(e - s);
				vs->h264_pos = (size_t)e;
				if (out_pts) {
					*out_pts = -1;
				}
				return 0;
			}

			if (vs->h264_file_off >= vs->file_size) {
				if (s >= 0 && vs->h264_len - (size_t)s > 3) {
					*out_ptr = vs->h264_chunk + s;
					*out_len = vs->h264_len - (size_t)s;
					vs->h264_pos = vs->h264_len;
					if (out_pts) {
						*out_pts = -1;
					}
					return 0;
				}
				if (!loop) {
					return -ENODATA;
				}
				video_source_rewind(vs);
			} else {
				/* Shift remainder to front; drop if a single NAL fills the buffer */
				size_t new_pos = (s < 0) ? (vs->h264_len > 2 ? vs->h264_len - 2 : 0)
							 : (size_t)s;
				if (new_pos == 0 && vs->h264_len >= vs->h264_cap) {
					new_pos = vs->h264_len;
				}
				if (new_pos > 0) {
					size_t keep = vs->h264_len - new_pos;

					if (keep > 0) {
						memmove(vs->h264_chunk, vs->h264_chunk + new_pos,
							keep);
					}
					vs->h264_len = keep;
					vs->h264_pos = 0;
				}
			}

			size_t space = vs->h264_cap - vs->h264_len;
			size_t rem = (size_t)MIN((uint64_t)space,
						 vs->file_size - vs->h264_file_off);
			if (rem > 0) {
				int ret = vs_read_at(vs, vs->h264_file_off,
						     vs->h264_chunk + vs->h264_len, rem);
				if (ret != 0) {
					return ret;
				}
				vs->h264_file_off += rem;
				vs->h264_len += rem;
			}
		}
	}

	return -EINVAL;
}
