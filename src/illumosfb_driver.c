/*
 * Copyright (c) 2026 Mike Aldred
 * Copyright (c) 2001-2002 Matthieu Herrb
 * All rights reserved.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * illumosfb_driver.c - Xorg DDX driver for illumos framebuffer
 *
 * A simple framebuffer-based Xorg driver for illumos systems using the
 * UEFI GOP framebuffer exposed via /dev/fb0.  Modeled after xf86-video-wsfb
 * (NetBSD) and xf86-video-scfb (FreeBSD).
 *
 * Uses FBIOGATTR to query framebuffer parameters, mmap for framebuffer
 * access, ShadowFB for software rendering, and KDSETMODE for console
 * switching.
 */

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/fbio.h>
#include <sys/kd.h>
#include <sys/visual_io.h>

#include "xorg-server.h"
#include "xf86.h"
#include "xf86_OSproc.h"

#include "mipointer.h"
#include "micmap.h"
#include "colormapst.h"

#include "fb.h"
#include "shadow.h"
#include "damage.h"

#include <sys/auxv.h>
#include <immintrin.h>

#define	ILFB_VERSION		1
#define	ILFB_NAME		"illumosfb"
#define	ILFB_DRIVER_NAME	"illumosfb"
#define	ILFB_DEFAULT_DEV	"/dev/fb0"

/*
 * Streaming copy function type.  Used for shadow-to-framebuffer
 * copies via non-temporal stores, avoiding CPU cache pollution.
 */
typedef void (*IlFbCopyFunc)(void *, const void *, size_t);

/* Private data */
typedef struct {
	int			fd;
	unsigned char		*fbmem;
	size_t			fbmem_len;
	int			linebytes;
	int			width;
	int			height;
	int			depth;

	void			*shadow;
	Bool			shadowFB;
	IlFbCopyFunc		stream_copy;

	CloseScreenProcPtr	CloseScreen;
	CreateScreenResourcesProcPtr CreateScreenResources;

	EntityInfoPtr		pEnt;
	OptionInfoPtr		Options;
} IlFbRec, *IlFbPtr;

#define	ILFBPTR(p)	((IlFbPtr)((p)->driverPrivate))

/* Options */
typedef enum {
	OPTION_SHADOW_FB,
	OPTION_DEVICE,
} IlFbOpts;

static const OptionInfoRec IlFbOptions[] = {
	{ OPTION_SHADOW_FB,	"ShadowFB",	OPTV_BOOLEAN,	{0}, FALSE },
	{ OPTION_DEVICE,	"Device",	OPTV_STRING,	{0}, FALSE },
	{ -1,			NULL,		OPTV_NONE,	{0}, FALSE }
};

/* Chipsets */
static SymTabRec IlFbChipsets[] = {
	{ 0, ILFB_NAME },
	{ -1, NULL }
};

/* Forward declarations */
static Bool IlFbProbe(DriverPtr drv, int flags);
static Bool IlFbPreInit(ScrnInfoPtr pScrn, int flags);
static Bool IlFbScreenInit(ScreenPtr pScreen, int argc, char **argv);
static Bool IlFbCloseScreen(ScreenPtr pScreen);
static Bool IlFbEnterVT(ScrnInfoPtr pScrn);
static void IlFbLeaveVT(ScrnInfoPtr pScrn);
static Bool IlFbSwitchMode(ScrnInfoPtr pScrn, DisplayModePtr mode);
static ModeStatus IlFbValidMode(ScrnInfoPtr pScrn, DisplayModePtr mode,
    Bool verbose, int flags);
static Bool IlFbSaveScreen(ScreenPtr pScreen, int mode);
static Bool IlFbDriverFunc(ScrnInfoPtr pScrn, xorgDriverFuncOp op,
    void *ptr);

static const OptionInfoRec *
IlFbAvailableOptions(int chipid, int busid)
{
	return (IlFbOptions);
}

static void
IlFbIdentify(int flags)
{
	xf86PrintChipsets(ILFB_NAME,
	    "driver for illumos framebuffer", IlFbChipsets);
}

_X_EXPORT DriverRec ILLUMOSFB = {
	ILFB_VERSION,
	ILFB_DRIVER_NAME,
	IlFbIdentify,
	IlFbProbe,
	IlFbAvailableOptions,
	NULL,
	0,
	IlFbDriverFunc,
	NULL,			/* supported_devices */
	NULL,			/* PciProbe */
	NULL			/* platformProbe */
};

/* Module setup */
static pointer
IlFbSetup(pointer module, pointer opts, int *errmaj, int *errmin)
{
	static Bool setupDone = FALSE;

	if (!setupDone) {
		setupDone = TRUE;
		xf86AddDriver(&ILLUMOSFB, module, HaveDriverFuncs);
		return ((pointer)1);
	} else {
		if (errmaj != NULL)
			*errmaj = LDR_ONCEONLY;
		return (NULL);
	}
}

static XF86ModuleVersionInfo IlFbVersRec = {
	ILFB_DRIVER_NAME,
	"illumos",
	MODINFOSTRING1,
	MODINFOSTRING2,
	XORG_VERSION_CURRENT,
	0, 1, 0,		/* version major.minor.patch */
	ABI_CLASS_VIDEODRV,
	ABI_VIDEODRV_VERSION,
	MOD_CLASS_VIDEODRV,
	{0, 0, 0, 0}
};

_X_EXPORT XF86ModuleData illumosfbModuleData = {
	&IlFbVersRec, IlFbSetup, NULL
};

/*
 * DriverFunc - Tell the server we don't need VGA or PCI I/O.
 */
static Bool
IlFbDriverFunc(ScrnInfoPtr pScrn, xorgDriverFuncOp op, void *ptr)
{
	xorgHWFlags *flag;

	switch (op) {
	case GET_REQUIRED_HW_INTERFACES:
		flag = (xorgHWFlags *)ptr;
		(*flag) = 0;
		return (TRUE);
	default:
		return (FALSE);
	}
}

/*
 * Streaming copy functions for shadow-to-framebuffer updates.
 *
 * These use non-temporal stores (MOVNTDQ/VMOVNTDQ) to write
 * directly to the framebuffer's write-combining memory without
 * polluting the CPU cache.  The kernel maps /dev/fb0 with
 * DDI_MERGING_OK_ACC (write-combining via PAT entry 6), so
 * non-temporal stores are the optimal write strategy.
 *
 * Each function handles arbitrary alignment and length by
 * falling back to byte copies for head/tail regions that
 * don't fill a full SIMD register.
 *
 * The functions are compiled with target attributes so the
 * rest of the driver doesn't require AVX/AVX-512 support.
 */

__attribute__((target("sse2")))
static void
ilfb_stream_copy_sse2(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	size_t head, bulk, tail;

	if (n < 16) {
		(void) memcpy(d, s, n);
		return;
	}

	/* Copy unaligned head to reach 16-byte boundary */
	head = (16 - ((uintptr_t)d & 15)) & 15;
	if (head > 0) {
		(void) memcpy(d, s, head);
		d += head;
		s += head;
		n -= head;
	}

	/* Bulk: 64 bytes per iteration (4x 16-byte stores) */
	bulk = n & ~(size_t)63;
	tail = n & 63;

	while (bulk >= 64) {
		__m128i v0 = _mm_loadu_si128(
		    (const __m128i *)(s));
		__m128i v1 = _mm_loadu_si128(
		    (const __m128i *)(s + 16));
		__m128i v2 = _mm_loadu_si128(
		    (const __m128i *)(s + 32));
		__m128i v3 = _mm_loadu_si128(
		    (const __m128i *)(s + 48));
		_mm_stream_si128((__m128i *)(d), v0);
		_mm_stream_si128((__m128i *)(d + 16), v1);
		_mm_stream_si128((__m128i *)(d + 32), v2);
		_mm_stream_si128((__m128i *)(d + 48), v3);
		d += 64;
		s += 64;
		bulk -= 64;
	}

	/* Remaining 16-byte chunks */
	while (tail >= 16) {
		__m128i v = _mm_loadu_si128(
		    (const __m128i *)s);
		_mm_stream_si128((__m128i *)d, v);
		d += 16;
		s += 16;
		tail -= 16;
	}

	if (tail > 0)
		(void) memcpy(d, s, tail);

	_mm_sfence();
}

__attribute__((target("avx2")))
static void
ilfb_stream_copy_avx2(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	size_t head, bulk, tail;

	if (n < 32) {
		(void) memcpy(d, s, n);
		return;
	}

	/* Align destination to 32 bytes */
	head = (32 - ((uintptr_t)d & 31)) & 31;
	if (head > 0) {
		(void) memcpy(d, s, head);
		d += head;
		s += head;
		n -= head;
	}

	/* Bulk: 128 bytes per iteration (4x 32-byte stores) */
	bulk = n & ~(size_t)127;
	tail = n & 127;

	while (bulk >= 128) {
		__m256i v0 = _mm256_loadu_si256(
		    (const __m256i *)(s));
		__m256i v1 = _mm256_loadu_si256(
		    (const __m256i *)(s + 32));
		__m256i v2 = _mm256_loadu_si256(
		    (const __m256i *)(s + 64));
		__m256i v3 = _mm256_loadu_si256(
		    (const __m256i *)(s + 96));
		_mm256_stream_si256((__m256i *)(d), v0);
		_mm256_stream_si256(
		    (__m256i *)(d + 32), v1);
		_mm256_stream_si256(
		    (__m256i *)(d + 64), v2);
		_mm256_stream_si256(
		    (__m256i *)(d + 96), v3);
		d += 128;
		s += 128;
		bulk -= 128;
	}

	/* Remaining 32-byte chunks */
	while (tail >= 32) {
		__m256i v = _mm256_loadu_si256(
		    (const __m256i *)s);
		_mm256_stream_si256((__m256i *)d, v);
		d += 32;
		s += 32;
		tail -= 32;
	}

	if (tail > 0)
		(void) memcpy(d, s, tail);

	_mm_sfence();
}

__attribute__((target("avx512f")))
static void
ilfb_stream_copy_avx512(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;
	size_t head, bulk, tail;

	if (n < 64) {
		(void) memcpy(d, s, n);
		return;
	}

	/* Align destination to 64 bytes */
	head = (64 - ((uintptr_t)d & 63)) & 63;
	if (head > 0) {
		(void) memcpy(d, s, head);
		d += head;
		s += head;
		n -= head;
	}

	/* Bulk: 256 bytes per iteration (4x 64-byte stores) */
	bulk = n & ~(size_t)255;
	tail = n & 255;

	while (bulk >= 256) {
		__m512i v0 = _mm512_loadu_si512(
		    (const __m512i *)(s));
		__m512i v1 = _mm512_loadu_si512(
		    (const __m512i *)(s + 64));
		__m512i v2 = _mm512_loadu_si512(
		    (const __m512i *)(s + 128));
		__m512i v3 = _mm512_loadu_si512(
		    (const __m512i *)(s + 192));
		_mm512_stream_si512(
		    (__m512i *)(d), v0);
		_mm512_stream_si512(
		    (__m512i *)(d + 64), v1);
		_mm512_stream_si512(
		    (__m512i *)(d + 128), v2);
		_mm512_stream_si512(
		    (__m512i *)(d + 192), v3);
		d += 256;
		s += 256;
		bulk -= 256;
	}

	/* Remaining 64-byte chunks */
	while (tail >= 64) {
		__m512i v = _mm512_loadu_si512(
		    (const __m512i *)s);
		_mm512_stream_si512((__m512i *)d, v);
		d += 64;
		s += 64;
		tail -= 64;
	}

	if (tail > 0)
		(void) memcpy(d, s, tail);

	_mm_sfence();
}

/*
 * Detect the widest SIMD streaming store capability
 * using the illumos getisax(2) interface.
 */
static void
IlFbDetectSIMD(ScrnInfoPtr pScrn, IlFbPtr fPtr)
{
	uint32_t hwcap[3];
	uint_t n;
	const char *name;

	(void) memset(hwcap, 0, sizeof (hwcap));
	n = getisax(hwcap, 3);

	if (n >= 2 && (hwcap[1] & AV_386_2_AVX512F)) {
		fPtr->stream_copy = ilfb_stream_copy_avx512;
		name = "AVX-512";
	} else if (n >= 2 &&
	    (hwcap[1] & AV_386_2_AVX2)) {
		fPtr->stream_copy = ilfb_stream_copy_avx2;
		name = "AVX2";
	} else {
		fPtr->stream_copy = ilfb_stream_copy_sse2;
		name = "SSE2";
	}

	xf86DrvMsg(pScrn->scrnIndex, X_INFO,
	    "Streaming stores: %s\n", name);
}

/*
 * Open the framebuffer device, verify it's an illumos_fb, and query attrs.
 * Returns fd on success, -1 on failure.
 */
static int
IlFbOpenDev(ScrnInfoPtr pScrn, const char *dev, IlFbPtr fPtr)
{
	struct vis_identifier ident;
	struct fbgattr attr;
	struct gfxfb_info *gfxfb;
	int fd;

	fd = open(dev, O_RDWR);
	if (fd < 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "open %s: %s\n", dev, strerror(errno));
		return (-1);
	}

	/* Verify this is an illumos framebuffer */
	if (ioctl(fd, VIS_GETIDENTIFIER, &ident) != 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "VIS_GETIDENTIFIER failed: %s\n",
		    strerror(errno));
		close(fd);
		return (-1);
	}

	xf86DrvMsg(pScrn->scrnIndex, X_INFO,
	    "Visual identifier: \"%s\"\n", ident.name);

	if (strcmp(ident.name, "illumos_fb") != 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "Not an illumos framebuffer (got \"%s\")\n",
		    ident.name);
		close(fd);
		return (-1);
	}

	/* Get framebuffer attributes */
	if (ioctl(fd, FBIOGATTR, &attr) != 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "FBIOGATTR failed: %s\n", strerror(errno));
		close(fd);
		return (-1);
	}

	fPtr->width = attr.fbtype.fb_width;
	fPtr->height = attr.fbtype.fb_height;
	fPtr->depth = attr.fbtype.fb_depth;
	fPtr->fbmem_len = attr.fbtype.fb_size;

	/* Validate framebuffer parameters */
	if (fPtr->width <= 0 || fPtr->height <= 0 ||
	    fPtr->depth <= 0 || fPtr->fbmem_len == 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "Invalid framebuffer: %dx%d, %d bpp, "
		    "size %zu\n", fPtr->width, fPtr->height,
		    fPtr->depth, fPtr->fbmem_len);
		close(fd);
		return (-1);
	}

	/* Get pitch from gfxfb_info in dev_specific */
	gfxfb = (struct gfxfb_info *)attr.sattr.dev_specific;
	fPtr->linebytes = gfxfb->pitch;

	if (fPtr->linebytes == 0)
		fPtr->linebytes = fPtr->width * (fPtr->depth / 8);

	xf86DrvMsg(pScrn->scrnIndex, X_INFO,
	    "Framebuffer: %dx%d, %d bpp, pitch %d, size %zu\n",
	    fPtr->width, fPtr->height, fPtr->depth,
	    fPtr->linebytes, fPtr->fbmem_len);

	return (fd);
}

static Bool
IlFbProbe(DriverPtr drv, int flags)
{
	int numDevSections;
	GDevPtr *devSections;
	int i, entity;
	Bool foundScreen = FALSE;

	if (flags & PROBE_DETECT)
		return (FALSE);

	numDevSections = xf86MatchDevice(ILFB_DRIVER_NAME, &devSections);
	if (numDevSections <= 0)
		return (FALSE);

	for (i = 0; i < numDevSections; i++) {
		ScrnInfoPtr pScrn = NULL;
		const char *dev;
		int fd;

		dev = xf86FindOptionValue(devSections[i]->options, "Device");
		if (dev == NULL)
			dev = ILFB_DEFAULT_DEV;

		fd = open(dev, O_RDWR);
		if (fd < 0)
			continue;
		close(fd);

		entity = xf86ClaimFbSlot(drv, 0, devSections[i], TRUE);
		pScrn = xf86ConfigFbEntity(NULL, 0, entity,
		    NULL, NULL, NULL, NULL);

		if (pScrn != NULL) {
			foundScreen = TRUE;
			pScrn->driverVersion = ILFB_VERSION;
			pScrn->driverName = ILFB_DRIVER_NAME;
			pScrn->name = ILFB_NAME;
			pScrn->Probe = IlFbProbe;
			pScrn->PreInit = IlFbPreInit;
			pScrn->ScreenInit = IlFbScreenInit;
			pScrn->SwitchMode = IlFbSwitchMode;
			pScrn->AdjustFrame = NULL;
			pScrn->EnterVT = IlFbEnterVT;
			pScrn->LeaveVT = IlFbLeaveVT;
			pScrn->ValidMode = IlFbValidMode;
		}
	}

	free(devSections);
	return (foundScreen);
}

static void
IlFbFreePrivate(ScrnInfoPtr pScrn)
{
	IlFbPtr fPtr = ILFBPTR(pScrn);

	if (fPtr == NULL)
		return;

	if (fPtr->fd >= 0) {
		close(fPtr->fd);
		fPtr->fd = -1;
	}

	free(fPtr->pEnt);
	fPtr->pEnt = NULL;

	free(fPtr->Options);
	fPtr->Options = NULL;

	free(fPtr);
	pScrn->driverPrivate = NULL;
}

static Bool
IlFbPreInit(ScrnInfoPtr pScrn, int flags)
{
	IlFbPtr fPtr;
	const char *dev;
	int defaultDepth;
	Gamma zeros = {0.0, 0.0, 0.0};
	rgb zeros_rgb = {0, 0, 0};
	DisplayModePtr mode;

	if (flags & PROBE_DETECT)
		return (FALSE);

	if (pScrn->numEntities != 1)
		return (FALSE);

	/* Allocate private data */
	if (pScrn->driverPrivate == NULL)
		pScrn->driverPrivate = xnfcalloc(sizeof (IlFbRec), 1);
	fPtr = ILFBPTR(pScrn);
	fPtr->fd = -1;

	fPtr->pEnt = xf86GetEntityInfo(pScrn->entityList[0]);

	if (pScrn->confScreen != NULL)
		pScrn->monitor = pScrn->confScreen->monitor;

	/*
	 * Skip xf86CollectOptions() — it dereferences pScrn->display
	 * unconditionally, which can be NULL for xf86ClaimFbSlot
	 * entities.  The reference drivers (wsfb, scfb) call it but
	 * then pass pEnt->device->options to xf86ProcessOptions()
	 * anyway, so its output is unused.  We go straight to the
	 * device options.
	 */
	fPtr->Options = malloc(sizeof (IlFbOptions));
	if (fPtr->Options == NULL)
		goto fail;
	memcpy(fPtr->Options, IlFbOptions, sizeof (IlFbOptions));

	if (fPtr->pEnt->device != NULL) {
		xf86ProcessOptions(pScrn->scrnIndex,
		    fPtr->pEnt->device->options, fPtr->Options);
	}

	dev = ILFB_DEFAULT_DEV;
	if (fPtr->pEnt->device != NULL) {
		const char *optdev = xf86FindOptionValue(
		    fPtr->pEnt->device->options, "Device");
		if (optdev != NULL)
			dev = optdev;
	}

	/* Open device and query parameters */
	fPtr->fd = IlFbOpenDev(pScrn, dev, fPtr);
	if (fPtr->fd < 0)
		goto fail;

	/* ShadowFB defaults to TRUE */
	fPtr->shadowFB = xf86ReturnOptValBool(fPtr->Options,
	    OPTION_SHADOW_FB, TRUE);

	/* Detect SIMD for streaming shadow copies */
	if (fPtr->shadowFB)
		IlFbDetectSIMD(pScrn, fPtr);

	/* Set depth and bpp */
	defaultDepth = fPtr->depth <= 24 ? fPtr->depth : 24;
	if (!xf86SetDepthBpp(pScrn, defaultDepth, defaultDepth,
	    fPtr->depth,
	    fPtr->depth >= 24 ? Support24bppFb | Support32bppFb : 0))
		goto fail;

	xf86PrintDepthBpp(pScrn);

	/* Color weight for depth > 8 */
	if (pScrn->depth > 8) {
		if (!xf86SetWeight(pScrn, zeros_rgb, zeros_rgb))
			goto fail;
	}

	/* Default visual */
	if (!xf86SetDefaultVisual(pScrn, -1))
		goto fail;

	if (pScrn->depth > 8 && pScrn->defaultVisual != TrueColor) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "Default visual (%s) not supported at "
		    "depth %d\n",
		    xf86GetVisualName(pScrn->defaultVisual),
		    pScrn->depth);
		goto fail;
	}

	/* Gamma */
	if (!xf86SetGamma(pScrn, zeros))
		goto fail;

	pScrn->progClock = TRUE;
	pScrn->rgbBits = 8;
	pScrn->chipset = ILFB_NAME;
	pScrn->videoRam = fPtr->fbmem_len / 1024;

	xf86DrvMsg(pScrn->scrnIndex, X_INFO,
	    "Using ShadowFB: %s\n",
	    fPtr->shadowFB ? "Yes" : "No");

	/* Create a single fixed display mode */
	mode = xnfcalloc(sizeof (DisplayModeRec), 1);
	mode->prev = mode;
	mode->next = mode;
	mode->name = "current";
	mode->status = MODE_OK;
	mode->type = M_T_BUILTIN;
	mode->Clock = 0;
	mode->HDisplay = fPtr->width;
	mode->HSyncStart = fPtr->width;
	mode->HSyncEnd = fPtr->width;
	mode->HTotal = fPtr->width;
	mode->VDisplay = fPtr->height;
	mode->VSyncStart = fPtr->height;
	mode->VSyncEnd = fPtr->height;
	mode->VTotal = fPtr->height;

	pScrn->currentMode = pScrn->modes = mode;
	pScrn->virtualX = fPtr->width;
	pScrn->virtualY = fPtr->height;
	/*
	 * displayWidth is the stride used by fbScreenInit.  When using
	 * ShadowFB, it applies to the shadow buffer which is tightly
	 * packed (no padding).  The real framebuffer pitch is only used
	 * in the WindowLinear callback.
	 */
	if (fPtr->shadowFB)
		pScrn->displayWidth = fPtr->width;
	else
		pScrn->displayWidth =
		    fPtr->linebytes / (fPtr->depth / 8);

	/* DPI */
	xf86SetDpi(pScrn, 0, 0);

	/* Load required modules */
	if (xf86LoadSubModule(pScrn, "fb") == NULL)
		goto fail;

	if (fPtr->shadowFB) {
		if (xf86LoadSubModule(pScrn, "shadow") == NULL)
			goto fail;
	}

	return (TRUE);

fail:
	IlFbFreePrivate(pScrn);
	return (FALSE);
}

/*
 * ShadowFB callbacks
 */
static void *
IlFbWindowLinear(ScreenPtr pScreen, CARD32 row, CARD32 offset,
    int mode, CARD32 *size, void *closure)
{
	ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
	IlFbPtr fPtr = ILFBPTR(pScrn);

	*size = fPtr->linebytes;
	return ((uint8_t *)fPtr->fbmem + row * fPtr->linebytes + offset);
}

/*
 * Custom shadow update using streaming stores.
 *
 * Replaces shadowUpdatePacked with a version that uses
 * non-temporal stores for the shadow-to-framebuffer copy.
 * The Damage extension tracks dirty regions, so we only
 * copy scanlines within damaged rectangles.
 */
static void
IlFbShadowUpdate(ScreenPtr pScreen, shadowBufPtr pBuf)
{
	ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
	IlFbPtr fPtr = ILFBPTR(pScrn);
	RegionPtr damage = DamageRegion(pBuf->pDamage);
	int nbox = RegionNumRects(damage);
	BoxPtr pbox = RegionRects(damage);
	PixmapPtr pPixmap = pBuf->pPixmap;
	int bpp = pPixmap->drawable.bitsPerPixel;
	int stride = pPixmap->devKind;
	uint8_t *shaBase = (uint8_t *)pPixmap->devPrivate.ptr;
	int y;
	CARD32 winSize;

	while (nbox--) {
		int x1 = pbox->x1;
		int x2 = pbox->x2;
		int w = (x2 - x1) * (bpp / 8);
		int off = x1 * (bpp / 8);

		for (y = pbox->y1; y < pbox->y2; y++) {
			uint8_t *src = shaBase +
			    y * stride + off;
			uint8_t *dst = (uint8_t *)
			    pBuf->window(pScreen, y, off,
			    SHADOW_WINDOW_WRITE,
			    &winSize, pBuf->closure);
			fPtr->stream_copy(dst, src, w);
		}
		pbox++;
	}
}

static Bool
IlFbCreateScreenResources(ScreenPtr pScreen)
{
	ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
	IlFbPtr fPtr = ILFBPTR(pScrn);
	PixmapPtr pPixmap;
	Bool ret;

	pScreen->CreateScreenResources = fPtr->CreateScreenResources;
	ret = pScreen->CreateScreenResources(pScreen);
	pScreen->CreateScreenResources = IlFbCreateScreenResources;

	if (!ret)
		return (FALSE);

	pPixmap = pScreen->GetScreenPixmap(pScreen);

	if (!shadowAdd(pScreen, pPixmap,
	    IlFbShadowUpdate, IlFbWindowLinear,
	    SHADOW_ROTATE_0, NULL)) {
		return (FALSE);
	}

	return (TRUE);
}

static Bool
IlFbShadowInit(ScreenPtr pScreen)
{
	ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
	IlFbPtr fPtr = ILFBPTR(pScrn);

	if (!shadowSetup(pScreen))
		return (FALSE);

	fPtr->CreateScreenResources = pScreen->CreateScreenResources;
	pScreen->CreateScreenResources = IlFbCreateScreenResources;

	return (TRUE);
}

static Bool
IlFbScreenInit(ScreenPtr pScreen, int argc, char **argv)
{
	ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
	IlFbPtr fPtr = ILFBPTR(pScrn);
	VisualPtr visual;
	int ret;

	/* mmap the framebuffer */
	fPtr->fbmem = mmap(NULL, fPtr->fbmem_len,
	    PROT_READ | PROT_WRITE, MAP_SHARED, fPtr->fd, 0);
	if (fPtr->fbmem == MAP_FAILED) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "mmap failed: %s\n", strerror(errno));
		fPtr->fbmem = NULL;
		return (FALSE);
	}

	/* Switch to graphics mode */
	if (ioctl(fPtr->fd, KDSETMODE, KD_GRAPHICS) != 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
		    "KDSETMODE KD_GRAPHICS: %s\n",
		    strerror(errno));
	}

	pScrn->vtSema = TRUE;

	/* Set up visuals */
	miClearVisualTypes();

	if (pScrn->bitsPerPixel > 8) {
		if (!miSetVisualTypes(pScrn->depth,
		    TrueColorMask, pScrn->rgbBits, TrueColor))
			goto fail;
	} else {
		if (!miSetVisualTypes(pScrn->depth,
		    miGetDefaultVisualMask(pScrn->depth),
		    pScrn->rgbBits, pScrn->defaultVisual))
			goto fail;
	}

	if (!miSetPixmapDepths())
		goto fail;

	/* Allocate shadow buffer if needed */
	if (fPtr->shadowFB) {
		fPtr->shadow = calloc(1, pScrn->virtualX *
		    pScrn->virtualY *
		    (pScrn->bitsPerPixel / 8));
		if (fPtr->shadow == NULL) {
			xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
			    "Failed to allocate shadow "
			    "buffer\n");
			goto fail;
		}
	}

	/* Initialize the framebuffer */
	ret = fbScreenInit(pScreen,
	    fPtr->shadowFB ? fPtr->shadow : fPtr->fbmem,
	    pScrn->virtualX, pScrn->virtualY,
	    pScrn->xDpi, pScrn->yDpi,
	    pScrn->displayWidth,
	    pScrn->bitsPerPixel);
	if (!ret)
		goto fail;

	/* Fix visual RGB ordering for TrueColor */
	if (pScrn->bitsPerPixel > 8) {
		visual = pScreen->visuals +
		    pScreen->numVisuals;
		while (--visual >= pScreen->visuals) {
			if ((visual->class | DynamicClass) ==
			    DirectColor) {
				visual->offsetRed =
				    pScrn->offset.red;
				visual->offsetGreen =
				    pScrn->offset.green;
				visual->offsetBlue =
				    pScrn->offset.blue;
				visual->redMask =
				    pScrn->mask.red;
				visual->greenMask =
				    pScrn->mask.green;
				visual->blueMask =
				    pScrn->mask.blue;
			}
		}
	}

	/* RENDER extension */
	if (pScrn->bitsPerPixel >= 8) {
		if (!fbPictureInit(pScreen, NULL, 0)) {
			xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
			    "RENDER extension init failed\n");
		}
	}

	/* ShadowFB */
	if (fPtr->shadowFB && !IlFbShadowInit(pScreen))
		goto fail;

	xf86SetBlackWhitePixels(pScreen);
	xf86SetBackingStore(pScreen);

	/* Software cursor */
	miDCInitialize(pScreen, xf86GetPointerScreenFuncs());

	/* Colormap */
	if (!miCreateDefColormap(pScreen))
		goto fail;
	pScreen->SaveScreen = IlFbSaveScreen;

	/* Wrap CloseScreen */
	fPtr->CloseScreen = pScreen->CloseScreen;
	pScreen->CloseScreen = IlFbCloseScreen;

	return (TRUE);

fail:
	if (fPtr->shadow != NULL) {
		free(fPtr->shadow);
		fPtr->shadow = NULL;
	}
	if (fPtr->fbmem != NULL) {
		(void) ioctl(fPtr->fd, KDSETMODE, KD_TEXT);
		munmap(fPtr->fbmem, fPtr->fbmem_len);
		fPtr->fbmem = NULL;
	}
	pScrn->vtSema = FALSE;
	return (FALSE);
}

static Bool
IlFbCloseScreen(ScreenPtr pScreen)
{
	ScrnInfoPtr pScrn = xf86ScreenToScrn(pScreen);
	IlFbPtr fPtr = ILFBPTR(pScrn);

	if (fPtr->shadowFB) {
		shadowRemove(pScreen,
		    pScreen->GetScreenPixmap(pScreen));
		free(fPtr->shadow);
		fPtr->shadow = NULL;
	}

	if (pScrn->vtSema) {
		(void) ioctl(fPtr->fd, KDSETMODE, KD_TEXT);
		if (fPtr->fbmem != NULL) {
			munmap(fPtr->fbmem, fPtr->fbmem_len);
			fPtr->fbmem = NULL;
		}
	}

	pScrn->vtSema = FALSE;

	/*
	 * Do not close fd or free driverPrivate here.
	 * Those are PreInit resources that must survive
	 * across server resets (CloseScreen -> ScreenInit).
	 */

	pScreen->CloseScreen = fPtr->CloseScreen;
	return ((*pScreen->CloseScreen)(pScreen));
}

static Bool
IlFbEnterVT(ScrnInfoPtr pScrn)
{
	IlFbPtr fPtr = ILFBPTR(pScrn);

	/* Re-mmap framebuffer */
	fPtr->fbmem = mmap(NULL, fPtr->fbmem_len,
	    PROT_READ | PROT_WRITE, MAP_SHARED, fPtr->fd, 0);
	if (fPtr->fbmem == MAP_FAILED) {
		xf86DrvMsg(pScrn->scrnIndex, X_ERROR,
		    "EnterVT mmap failed: %s\n", strerror(errno));
		return (FALSE);
	}

	if (ioctl(fPtr->fd, KDSETMODE, KD_GRAPHICS) != 0) {
		xf86DrvMsg(pScrn->scrnIndex, X_WARNING,
		    "KDSETMODE KD_GRAPHICS: %s\n", strerror(errno));
	}

	pScrn->vtSema = TRUE;
	return (TRUE);
}

static void
IlFbLeaveVT(ScrnInfoPtr pScrn)
{
	IlFbPtr fPtr = ILFBPTR(pScrn);

	(void) ioctl(fPtr->fd, KDSETMODE, KD_TEXT);
	munmap(fPtr->fbmem, fPtr->fbmem_len);
	fPtr->fbmem = NULL;
	pScrn->vtSema = FALSE;
}

static Bool
IlFbSwitchMode(ScrnInfoPtr pScrn, DisplayModePtr mode)
{
	return (TRUE);
}

static ModeStatus
IlFbValidMode(ScrnInfoPtr pScrn, DisplayModePtr mode, Bool verbose, int flags)
{
	return (MODE_OK);
}

static Bool
IlFbSaveScreen(ScreenPtr pScreen, int mode)
{
	return (TRUE);
}
