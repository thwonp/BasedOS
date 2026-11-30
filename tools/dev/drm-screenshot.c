/*
 * drm-screenshot.py in C, for a BasedOS without Python (a NextUI card has none): save what the
 * panel shows as a PNG, straight from DRM. Run as root:  drm-screenshot out.png
 * Finds the active CRTC's framebuffer (GETFB2), exports it as a dma-buf (PRIME) and maps it. Linear
 * XRGB/ARGB8888 only; a compressed or tiled buffer is reported, not decoded. The PNG is stored
 * uncompressed (deflate's stored blocks), so it needs no zlib; rotate-shot.py reads it as any PNG.
 * A developer tool, pushed to /tmp: never in the system image. Build (static):
 *   aarch64-buildroot-linux-gnu-gcc -O2 -static -o drm-screenshot drm-screenshot.c
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct mode_info {
	uint32_t clock;
	uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
	uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
	uint32_t vrefresh, flags, type;
	char name[32];
};
struct card_res {
	uint64_t fb_id_ptr, crtc_id_ptr, connector_id_ptr, encoder_id_ptr;
	uint32_t count_fbs, count_crtcs, count_connectors, count_encoders;
	uint32_t min_width, max_width, min_height, max_height;
};
struct crtc {
	uint64_t set_connectors_ptr;
	uint32_t count_connectors, crtc_id, fb_id, x, y, gamma_size, mode_valid;
	struct mode_info mode;
};
struct fb2 {
	uint32_t fb_id, width, height, pixel_format, flags;
	uint32_t handles[4], pitches[4], offsets[4];
	uint64_t modifier[4];
};
struct prime {
	uint32_t handle, flags;
	int32_t fd;
};

#define IOWR(nr, type) ((3u << 30) | ((unsigned)sizeof(type) << 16) | ('d' << 8) | (nr))

static uint32_t crc_table[256];
static void crc_init(void) {
	for (uint32_t n = 0; n < 256; n++) {
		uint32_t c = n;
		for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		crc_table[n] = c;
	}
}
static uint32_t crc_update(uint32_t c, const uint8_t *p, size_t n) {
	while (n--) c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
	return c;
}
static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

/* One chunk; data may be large, so the CRC runs over it as it's written. */
static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len) {
	uint8_t hdr[8];
	be32(hdr, len);
	memcpy(hdr + 4, type, 4);
	fwrite(hdr, 1, 8, f);
	uint32_t c = crc_update(0xFFFFFFFFu, (const uint8_t *)type, 4);
	if (len) { fwrite(data, 1, len, f); c = crc_update(c, data, len); }
	uint8_t crc[4];
	be32(crc, c ^ 0xFFFFFFFFu);
	fwrite(crc, 1, 4, f);
}

int main(int argc, char **argv) {
	if (argc != 2) { fprintf(stderr, "usage: %s out.png\n", argv[0]); return 2; }
	int dev = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (dev < 0) { perror("/dev/dri/card0"); return 1; }
	struct card_res res = {0};
	if (ioctl(dev, IOWR(0xA0, struct card_res), &res)) { perror("GETRESOURCES"); return 1; }
	uint32_t *ids = calloc(res.count_crtcs, sizeof(*ids));
	struct card_res res2 = { .crtc_id_ptr = (uintptr_t)ids, .count_crtcs = res.count_crtcs };
	if (ioctl(dev, IOWR(0xA0, struct card_res), &res2)) { perror("GETRESOURCES"); return 1; }
	struct crtc crtc = {0};
	uint32_t i;
	for (i = 0; i < res.count_crtcs; i++) {
		memset(&crtc, 0, sizeof(crtc));
		crtc.crtc_id = ids[i];
		if (ioctl(dev, IOWR(0xA1, struct crtc), &crtc) == 0 && crtc.fb_id) break;
	}
	if (i == res.count_crtcs) { fprintf(stderr, "no active CRTC\n"); return 1; }
	struct fb2 fb = { .fb_id = crtc.fb_id };
	if (ioctl(dev, IOWR(0xCE, struct fb2), &fb)) { perror("GETFB2"); return 1; }
	printf("crtc %u fb %u: %ux%u %.4s pitch %u modifier %#llx\n", crtc.crtc_id, fb.fb_id, fb.width,
		fb.height, (char *)&fb.pixel_format, fb.pitches[0], (unsigned long long)fb.modifier[0]);
	if (fb.modifier[0] != 0 && fb.modifier[0] != 0xFFFFFFFFFFFFFFull && (fb.flags & 2)) {
		fprintf(stderr, "framebuffer is compressed/tiled (modifier set); not decoded\n");
		return 1;
	}
	struct prime prime = { .handle = fb.handles[0], .flags = O_RDWR | O_CLOEXEC };
	if (ioctl(dev, IOWR(0x2D, struct prime), &prime)) { perror("PRIME_HANDLE_TO_FD"); return 1; }
	size_t size = (size_t)fb.pitches[0] * fb.height + fb.offsets[0];
	const uint8_t *m = mmap(NULL, size, PROT_READ, MAP_SHARED, prime.fd, 0);
	if (m == MAP_FAILED) { perror("mmap"); return 1; }

	uint32_t w = fb.width, h = fb.height, row = 1 + w * 3;
	/* zlib stream of stored blocks: one row per block (a row is well under 65535 bytes). */
	size_t zlen = 2 + (size_t)h * (5 + row) + 4;
	uint8_t *z = malloc(zlen), *p = z;
	if (!z) { fprintf(stderr, "out of memory\n"); return 1; }
	*p++ = 0x78; *p++ = 0x01;
	uint32_t a = 1, b = 0;
	for (uint32_t y = 0; y < h; y++) {
		*p++ = y == h - 1;          /* BFINAL on the last block, BTYPE 00 (stored) */
		*p++ = row & 0xFF; *p++ = row >> 8; *p++ = ~row & 0xFF; *p++ = (~row >> 8) & 0xFF;
		uint8_t *start = p;
		*p++ = 0;                   /* filter: none */
		const uint8_t *src = m + fb.offsets[0] + (size_t)y * fb.pitches[0];
		for (uint32_t x = 0; x < w; x++, src += 4) { *p++ = src[2]; *p++ = src[1]; *p++ = src[0]; }
		for (uint8_t *q = start; q < p; q++) { a = (a + *q) % 65521; b = (b + a) % 65521; }
	}
	be32(p, (b << 16) | a);
	p += 4;

	FILE *f = fopen(argv[1], "wb");
	if (!f) { perror(argv[1]); return 1; }
	crc_init();
	fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
	uint8_t ihdr[13];
	be32(ihdr, w); be32(ihdr + 4, h);
	ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
	chunk(f, "IHDR", ihdr, 13);
	chunk(f, "IDAT", z, (uint32_t)(p - z));
	chunk(f, "IEND", NULL, 0);
	if (fclose(f)) { perror(argv[1]); return 1; }
	printf("wrote %s (%ux%u)\n", argv[1], w, h);
	return 0;
}
