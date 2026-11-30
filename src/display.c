/*
 * opera-boot (GPL-2.0-only): clean-room minimal 3DO bootstrapper.
 *
 * display.c: boot-time screen painting.  The FZ-1-class machine this
 * ROM targets has 1MB VRAM; the ROM-installed startup VDL (built by
 * install_startup_vdl) scans the top 256KB of the combined DRAM+VRAM
 * aperture (0x2C0000 on a stock 2MB unit) as a 320x240x16bpp frame, and
 * dipir's job is to keep it painted while the OS loads.
 */
#include "opera-boot.h"

#define SCREEN_WIDTH   320
#define SCREEN_HEIGHT  240
#define SCREEN_DEPTH   16
#define BYTE_BITS             8
#define KIB_BYTES             (1UL << 10)
#define MIB_SHIFT             20
#define MIB_BYTES             (1UL << MIB_SHIFT)
#define SCREEN_BPL            (SCREEN_WIDTH * (SCREEN_DEPTH / BYTE_BITS))
#define VRAM_BYTES            MIB_BYTES
#define FRAMEBUFFER_RESERVE_BYTES (256 * KIB_BYTES)
#define FRAMEBUFFER_VRAM_OFF  (VRAM_BYTES - FRAMEBUFFER_RESERVE_BYTES)

// MSYS bank codes are 0 for absent and 1, 2, 3 for 1, 4, 16 MiB.
#define MSYS_DRAM0_SHIFT       5
#define MSYS_DRAM1_SHIFT       3
#define MSYS_DRAM_CODE_MASK    3
#define MSYS_DRAM_EXP_SHIFT    1
#define MSYS_DRAM_MIB_BIAS     2
#define MSYS_DRAM_SCALE(msys_, bank_shift_) \
  (1u << (((msys_) >> ((bank_shift_) - MSYS_DRAM_EXP_SHIFT)) & \
          (MSYS_DRAM_CODE_MASK << MSYS_DRAM_EXP_SHIFT)))

// Startup VDL derived from Opera's original power-on table. Pointers are
// absolute in the combined DRAM/VRAM aperture, including on MiSTer.
// Give both the bitmap and blanking entries a background command. A zero
// command count makes MiSTer's CLUT transfer counter wrap.
#define VDL_VRAM_OFF   0xB0000
#define STOCK_DRAM         (2 * MIB_BYTES)
#define MADAM_CLUTMID_OFF  0x580
#define MADAM_VDL_HEAD     (*(volatile u32 *)(MADAM_BASE + MADAM_CLUTMID_OFF))

#define VDL_WORD_BYTES       4
#define VDL_CURRENT_WORD     1
#define VDL_PREVIOUS_WORD    2
#define VDL_NEXT_WORD        3
#define VDL_HEADER_WORDS     (VDL_NEXT_WORD + 1)
#define VDL_COMMAND_SHIFT    9

#define VDL_BASE_DMA_FLAGS   0UL // 320-pixel stride, absolute links, no bitmap DMA.
#define VDL_LOAD_PREVIOUS    (1UL << 15)
#define VDL_LOAD_CURRENT     (1UL << 16)
#define VDL_BITMAP_DMA       (1UL << 21)
#define VDL_SCANOUT_FLAGS    ((VDL_BITMAP_DMA | VDL_LOAD_CURRENT) | VDL_LOAD_PREVIOUS)
#define VDL_DMA(flags_, commands_, lines_) \
  (((flags_) | ((commands_) << VDL_COMMAND_SHIFT)) | (lines_))

#define VDL_DISPLAY_CONTROL     0xC0000000UL
#define VDL_BACKGROUND_SELECT   0x20000000UL
#define VDL_H_INTERPOLATION     (1UL << 2)
#define VDL_V_INTERPOLATION     (1UL << 3)
#define VDL_BLUE_LSB_PIXEL      0x00000020UL
#define VDL_WIN_BLUE_LSB_PIXEL  0x00010000UL
#define VDL_STARTUP_DISPLAY \
  (((VDL_DISPLAY_CONTROL | VDL_H_INTERPOLATION) | VDL_V_INTERPOLATION) | \
   (VDL_BLUE_LSB_PIXEL | VDL_WIN_BLUE_LSB_PIXEL))

#define VDL_CLUT_SLOTS        32
#define VDL_CLUT_LAST_SLOT    (VDL_CLUT_SLOTS - 1)
#define VDL_CLUT_SLOT_SHIFT   24
#define RGB_CHANNEL_MAX       255UL
#define RGB_GRAY_REPLICATE    0x010101UL // One unit in each RGB byte.
#define STARTUP_BG_LEVEL      1
#define STARTUP_GRAY_30_LEVEL 248 // Preserve Opera's original slot 30.
#define VDL_RGB_GRAY(level_)  ((level_) * RGB_GRAY_REPLICATE)
#define VDL_CLUT_GRAY(slot_, level_) (((slot_) << VDL_CLUT_SLOT_SHIFT) | VDL_RGB_GRAY(level_))
#define VDL_RAMP_LEVEL(slot_) \
  ((((slot_) * RGB_CHANNEL_MAX) + (VDL_CLUT_LAST_SLOT / 2)) / VDL_CLUT_LAST_SLOT)
// Accept a literal slot only: the slot also supplies the rounded intensity.
#define VDL_RAMP_ENTRY(slot_) VDL_CLUT_GRAY(slot_##UL, VDL_RAMP_LEVEL(slot_##UL))
#define STARTUP_BG_WORD \
  ((VDL_DISPLAY_CONTROL | VDL_BACKGROUND_SELECT) | VDL_RGB_GRAY(STARTUP_BG_LEVEL))

#define VDL_PALETTE_LINES    16
#define VDL_PALETTE_WORDS    ((VDL_CLUT_SLOTS + VDL_BACKGROUND_WORDS) + 1) // Includes display control.
#define VDL_BACKGROUND_WORDS 1
#define VDL_TO_FIELD_END     0
#define VDL_PALETTE_ENTRY    0
#define VDL_BITMAP_ENTRY     (VDL_PALETTE_ENTRY + (VDL_HEADER_WORDS + VDL_PALETTE_WORDS))
#define VDL_BLANK_ENTRY      (VDL_BITMAP_ENTRY + (VDL_HEADER_WORDS + VDL_BACKGROUND_WORDS))
#define VDL_LINK(entry_)     ((STOCK_DRAM + VDL_VRAM_OFF) + ((entry_) * VDL_WORD_BYTES))
#define STOCK_FRAMEBUFFER    (STOCK_DRAM + FRAMEBUFFER_VRAM_OFF)

static const u32 startup_vdl[] =
  {
    // Blank while loading the palette and display control.
    VDL_DMA(VDL_BASE_DMA_FLAGS, VDL_PALETTE_WORDS, VDL_PALETTE_LINES),
    STOCK_FRAMEBUFFER,
    STOCK_FRAMEBUFFER,
    VDL_LINK(VDL_BITMAP_ENTRY),

    VDL_RAMP_ENTRY(0),
    VDL_RAMP_ENTRY(1),
    VDL_RAMP_ENTRY(2),
    VDL_RAMP_ENTRY(3),
    VDL_RAMP_ENTRY(4),
    VDL_RAMP_ENTRY(5),
    VDL_RAMP_ENTRY(6),
    VDL_RAMP_ENTRY(7),
    VDL_RAMP_ENTRY(8),
    VDL_RAMP_ENTRY(9),
    VDL_RAMP_ENTRY(10),
    VDL_RAMP_ENTRY(11),
    VDL_RAMP_ENTRY(12),
    VDL_RAMP_ENTRY(13),
    VDL_RAMP_ENTRY(14),
    VDL_RAMP_ENTRY(15),
    VDL_RAMP_ENTRY(16),
    VDL_RAMP_ENTRY(17),
    VDL_RAMP_ENTRY(18),
    VDL_RAMP_ENTRY(19),
    VDL_RAMP_ENTRY(20),
    VDL_RAMP_ENTRY(21),
    VDL_RAMP_ENTRY(22),
    VDL_RAMP_ENTRY(23),
    VDL_RAMP_ENTRY(24),
    VDL_RAMP_ENTRY(25),
    VDL_RAMP_ENTRY(26),
    VDL_RAMP_ENTRY(27),
    VDL_RAMP_ENTRY(28),
    VDL_RAMP_ENTRY(29),
    VDL_CLUT_GRAY((VDL_CLUT_LAST_SLOT - 1), STARTUP_GRAY_30_LEVEL),
    VDL_CLUT_GRAY(VDL_CLUT_LAST_SLOT, RGB_CHANNEL_MAX),
    STARTUP_BG_WORD,
    VDL_STARTUP_DISPLAY,

    // Scan all framebuffer rows.
    VDL_DMA((VDL_BASE_DMA_FLAGS | VDL_SCANOUT_FLAGS), VDL_BACKGROUND_WORDS, SCREEN_HEIGHT),
    STOCK_FRAMEBUFFER,
    STOCK_FRAMEBUFFER,
    VDL_LINK(VDL_BLANK_ENTRY),
    STARTUP_BG_WORD,

    // Blank to the next field.
    VDL_DMA(VDL_BASE_DMA_FLAGS, VDL_BACKGROUND_WORDS, VDL_TO_FIELD_END),
    STOCK_FRAMEBUFFER,
    STOCK_FRAMEBUFFER,
    VDL_LINK(VDL_PALETTE_ENTRY),
    STARTUP_BG_WORD
  };

static u32 dram_size(void);


// Publish only after the complete list is in VRAM. Rebase pointer words
// by slot, since the bitmap control word also lies in the aperture range.
void
install_startup_vdl(void)
{
  static const u8 ptr_idx[] =
    {
      (VDL_PALETTE_ENTRY + VDL_CURRENT_WORD),
      (VDL_PALETTE_ENTRY + VDL_PREVIOUS_WORD),
      (VDL_PALETTE_ENTRY + VDL_NEXT_WORD),
      (VDL_BITMAP_ENTRY + VDL_CURRENT_WORD),
      (VDL_BITMAP_ENTRY + VDL_PREVIOUS_WORD),
      (VDL_BITMAP_ENTRY + VDL_NEXT_WORD),
      (VDL_BLANK_ENTRY + VDL_CURRENT_WORD),
      (VDL_BLANK_ENTRY + VDL_PREVIOUS_WORD),
      (VDL_BLANK_ENTRY + VDL_NEXT_WORD)
    };
  u32 base = dram_size();
  u32 delta = (base - STOCK_DRAM);
  volatile u32 *dst = (volatile u32 *)(base + VDL_VRAM_OFF);
  u32 i;

  for(i = 0; i < (sizeof(startup_vdl) / sizeof(startup_vdl[0])); i++)
    dst[i] = startup_vdl[i];
  if(delta != 0)
    {
      for(i = 0; i < sizeof(ptr_idx); i++)
        dst[ptr_idx[i]] += delta;
    }

  MADAM_VDL_HEAD = (base + VDL_VRAM_OFF);
}

static
u32
dram_size(void)
{
  u32 msys = MADAM_MSYS;
  u32 bank0_scale = MSYS_DRAM_SCALE(msys, MSYS_DRAM0_SHIFT);
  u32 bank1_scale = MSYS_DRAM_SCALE(msys, MSYS_DRAM1_SHIFT);
  return (((bank0_scale >> MSYS_DRAM_MIB_BIAS) +
           (bank1_scale >> MSYS_DRAM_MIB_BIAS)) << MIB_SHIFT);
}

static u16 *video_buf(void)
{
  return (u16 *)(dram_size() + FRAMEBUFFER_VRAM_OFF);
}

static void fill16(u16 *p, u16 v, u32 words)
{
	while (words--)
		*p++ = v;
}

static u32 get_field(const u8 *buf, u32 index, u32 bits)
{
	if (bits <= 8) {
		u32 i = index * bits;
		return (buf[i >> 3] >> (8 - bits - (i & 7))) &
		       ((1u << bits) - 1);
	} else {
		u32 i = index * bits;
		const u16 *w = (const u16 *)buf;
		u32 off = i >> 4;
		u32 sh = 16 - bits - (i & 15);
		return (w[off] >> sh) & ((1u << bits) - 1);
	}
}

/* Truncating signed halve without a division libcall. */
static s32 half(s32 v)
{
	return (v < 0) ? -((-v) >> 1) : (v >> 1);
}

// Blit a bounded packed-pixel image centered on the 320x240 screen.
// Lines advance in pairs to match the hardware line interleave. Invalid
// optional images return 0 after blacking the framebuffer.
int
display_image(const void *image_,
              u32         image_size_,
              const u8   *pattern_)
{
  const VideoImage *image = (const VideoImage *)image_;
  const u8 *picture;
  u16 *videobuf = video_buf();
  u32 colorscale;
  s32 leftmargin, topmargin;
  s32 lines;
  u32 i;
  u32 bytes_per_picture_line;
  u32 line_bits;
  u32 pair_bytes;
  u32 pair_count;
  u32 payload_bytes;
  u32 last_pair_half;

	/* Vendor DefaultDisplayImage blacks the framebuffer BEFORE it
	 * validates the header: a corrupt splash on a booting disc shows
	 * black, not a stale banner.  Same order here. */
	fill16(videobuf, 0, (u32)SCREEN_BPL * SCREEN_HEIGHT / 2);

  if((image_ == NULL) || (pattern_ == NULL) ||
     (image_size_ < sizeof(VideoImage)))
    return 0;
  if(((u32)image_ & (sizeof(u32) - 1)) != 0)
    return 0;

  for(i = 0; i < sizeof(image->vi_Pattern); i++)
    if(image->vi_Pattern[i] != pattern_[i])
      return 0;
  if((image->vi_Depth == 0) || (image->vi_Depth > SCREEN_DEPTH) ||
     ((image->vi_Depth & (image->vi_Depth - 1)) != 0))
    return 0;
  if((image->vi_Width == 0) || (image->vi_Height == 0))
    return 0;

  // Supported depths are 1/2/4/8/16. Keep the existing truncated line
  // stride, even for subbyte rows: each pair reads 2 * width pixels,
  // then advances by 2 * floor(width * depth / 8) bytes.
  line_bits = ((u32)image->vi_Width * image->vi_Depth);
  bytes_per_picture_line = (line_bits >> 3);
  pair_bytes = ((line_bits + 3) >> 2);
  pair_count = (((u32)image->vi_Height + 1) >> 1);
  payload_bytes = (image_size_ - sizeof(VideoImage));
  if(pair_bytes > payload_bytes)
    return 0;

  // Odd heights still read a complete final pair. Its offset, halved,
  // fits u32: (32768 - 1) * (65535 * 2) < 2^32. Compare before
  // doubling so giant 16bpp dimensions cannot wrap the byte extent.
  last_pair_half = ((pair_count - 1) * bytes_per_picture_line);
  if(last_pair_half > ((payload_bytes - pair_bytes) >> 1))
    return 0;

  picture = ((const u8 *)image_ + sizeof(VideoImage));
  colorscale = ob_udiv((1u << SCREEN_DEPTH),
                      ((1u << image->vi_Depth) - 1));

	leftmargin = half(SCREEN_WIDTH - (s32)image->vi_Width);
	topmargin = half(SCREEN_HEIGHT - (s32)image->vi_Height);
	if (topmargin & 1)
		topmargin++;
	if (topmargin >= 0) {
		videobuf += topmargin * (SCREEN_BPL / 2);
		lines = image->vi_Height;
		/* Over-height headers (e.g. vi_Height = 243 with topmargin
		 * rounding to 0) would pair-write past the visible grid;
		 * the vendor lets those land in the off-visible pad,
		 * clamping here is strictly safer. */
		if (lines > SCREEN_HEIGHT)
			lines = SCREEN_HEIGHT;
	} else {
		picture += (u32)(-topmargin) * bytes_per_picture_line;
		lines = SCREEN_HEIGHT;
	}

	for (; lines > 0; lines -= 2) {
		u32 pix, ln, color;
		if(image->vi_Width <= SCREEN_WIDTH) {
			for (pix = 0; pix < image->vi_Width; pix++)
				for (ln = 0; ln < 2; ln++) {
					color = get_field(picture,
						2 * pix + ln, image->vi_Depth);
					color *= colorscale;
					if (color > 0xFFFF)
						color = 0xFFFF;
					videobuf[2 * (pix + (u32)leftmargin) + ln] =
						(u16)color;
				}
		} else {
			for (pix = 0; pix < SCREEN_WIDTH; pix++)
				for (ln = 0; ln < 2; ln++) {
					color = get_field(picture,
						2 * (pix + (u32)-leftmargin) + ln,
						image->vi_Depth);
					color *= colorscale;
					if (color > 0xFFFF)
						color = 0xFFFF;
					videobuf[2 * pix + ln] = (u16)color;
				}
		}
		videobuf += SCREEN_BPL;		/* advance two lines (u16s) */
		picture += bytes_per_picture_line * 2;
	}
	return 1;
}
