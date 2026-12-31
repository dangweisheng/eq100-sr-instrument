/*
 * 云朵 EQ100 (AMT630HV100 + FreeRTOS) MJPEG over TCP 10010 -> LCD layer0 (q100 port, v0)
 * Base: Official unmodified 云朵 Q100 APP (Q10000600HA0140006, 26130026 / 8450555 / Q10000600HA0140006)
 * Ported from: F510S V1.16 vid10010.c (same SDK family; LCD block same address, other libs re-located)
 *
 * q100 symbol map source: 第六轮静态定位报告 (2026-12-28)
 *   - Hook1 0x2006B65C bl 0x2008C1E4 (ncmlog task-create wrapper)  -> this file's entry
 *   - Hook2 0x200BF108 bl 0x2006334C (fb_push_ready)               -> hook_fb_push_ready
 *   - RX code/rodata: 0x2027C000..0x20283FFF (32 KiB cave, file was all 0xFF)
 *   - Control block : 0x20284000..0x20284FFF (RW)
 *   - NEW_FW_SIZE   : 0x00285000 (UPDF len @0x20) ; CRC-32/MPEG-2 @0x0C recomputed
 *
 * Safety properties (same as F510S):
 *   - Pure RX code + one small RW control block, everything else on the task stack
 *   - 384 KB 64B-aligned JPEG RX buffer allocated only during active session, freed on STOP/disconnect
 *   - Reuses the OEM idle dual YUV420 (NV12) buffers via vbuf_get_free (with state pre-check)
 *   - Never turns on LCD layer 0 until first JPEG frame decodes cleanly
 *   - 3-second watchdog + disconnect auto-restore back to OEM layer 1
 *   - Does NOT touch Bootloader, mcuapp.bin, BANI, ROMA, AWTK, or 10001/10002/10003
 *   - q100 v0: no splash, no subpage gesture, no 10011 telemetry (cloud-side counterparts not located yet)
 */

#include <stdint.h>

/* ---- Original F510S V1.05 verified function signatures ---- */
typedef int32_t (*fn_void_t)(void);
typedef uint32_t (*fn_u32_void_t)(void);
typedef void *(*fn_malloc_t)(uint32_t size);
typedef void (*fn_free_t)(void *ptr);
typedef int32_t (*fn_task_create_t)(void (*entry)(void *), const char *name,
                                    uint16_t stack_words, void *param,
                                    uint32_t prio, void **handle);
typedef void (*fn_vtask_delay_t)(uint32_t ticks);

typedef int32_t (*fn_fr_socket_t)(int32_t domain, int32_t type, int32_t proto);
typedef void *(*fn_fr_create_set_t)(void);
typedef void (*fn_fr_delete_set_t)(void *fdset);
typedef void (*fn_fr_fd_set_t)(int32_t sock, void *fdset, uint32_t bits);
typedef void (*fn_fr_fd_clr_t)(int32_t sock, void *fdset, uint32_t bits);
typedef uint32_t (*fn_fr_fd_isset_t)(int32_t sock, void *fdset);
typedef int32_t (*fn_fr_select_t)(void *fdset, uint32_t timeout_ticks);
typedef int32_t (*fn_fr_close_t)(int32_t sock);
typedef int32_t (*fn_fr_setsockopt_t)(int32_t sock, int32_t level, int32_t opt,
                                      const void *val, uint32_t len);
typedef int32_t (*fn_fr_recv_t)(int32_t sock, void *buf, uint32_t len, uint32_t flags);
typedef int32_t (*fn_fr_send_t)(int32_t sock, const void *buf, uint32_t len, uint32_t flags);
typedef void (*fn_ncm_cfg_sock_t)(int32_t sock);
typedef int32_t (*fn_ncm_connect_t)(int32_t sock, uint16_t port);

typedef void (*fn_dcache_clean_t)(uint32_t start, uint32_t end);
typedef void *(*fn_mfc_init_t)(int32_t fmt);
typedef void (*fn_mfc_uninit_t)(void *handle);

typedef struct {
    void     *mfc_handle; /* +0x00 */
    uint32_t  jpg_addr;   /* +0x04 [IN]  CPU VA */
    uint32_t  jpg_size;   /* +0x08 [IN]  bytes */
    uint32_t  y_addr;     /* +0x0C [IN]  out_buf CPU VA / [OUT] decoded Y */
    uint32_t  uv_addr;    /* +0x10 [OUT] decoded UV (NV12) */
    uint32_t  v_addr;     /* +0x14 [OUT] 0 */
    uint32_t  reserved;   /* +0x18 */
    uint16_t  width;      /* +0x1C [OUT] */
    uint16_t  height;     /* +0x1E [OUT] */
    uint16_t  coded_w;    /* +0x20 [OUT] */
    uint16_t  coded_h;    /* +0x22 [OUT] */
    uint32_t  out_fmt;    /* +0x24 [OUT] 0x20001 = YUV420SP (NV12) */
} mfc_jpeg_hdr_t; /* sizeof == 40 (0x28) */

typedef int32_t (*fn_mfc_jpegdec_t)(mfc_jpeg_hdr_t *hdr);

typedef int32_t (*fn_lcd_sync_t)(uint8_t layer);
typedef int32_t (*fn_lcd_size_t)(uint8_t layer, uint32_t w, uint32_t h);
typedef int32_t (*fn_lcd_fmt_t)(uint8_t layer, uint8_t fmt);
typedef int32_t (*fn_lcd_enable_t)(uint8_t layer, uint8_t en);
typedef int32_t (*fn_lcd_pos_t)(uint8_t layer, int32_t x, int32_t y);
typedef int32_t (*fn_lcd_addr_t)(uint8_t layer, uint32_t addr);
typedef int32_t (*fn_lcd_yuv420_t)(uint8_t layer, uint8_t mode);
typedef int32_t (*fn_lcd_vsync_t)(void);

typedef int32_t (*fn_vbuf_lock_t)(uint32_t timeout_ticks);
typedef void (*fn_vbuf_unlock_t)(void);
typedef uint32_t (*fn_vbuf_get_free_t)(void);
typedef void (*fn_vbuf_set_disp_t)(uint32_t addr);
typedef void (*fn_vbuf_release_t)(uint32_t addr);
typedef void (*fn_fb_push_t)(void *fb_node);

/* ---- Verified F510S V1.05 symbol addresses ---- */
#define FN_NCMLOG_INIT          ((fn_void_t)0x2008C1E4U) /* q100: ncmlog task-create wrapper */
#define FN_PVPORT_MALLOC        ((fn_malloc_t)0x200516C0U)
#define FN_VPORT_FREE           ((fn_free_t)0x20051898U)
#define FN_XPORT_GET_FREE_HEAP  ((fn_u32_void_t)0x20051A88U)
#define FN_XTASK_CREATE         ((fn_task_create_t)0x20051D98U)
#define FN_VTASK_DELAY          ((fn_vtask_delay_t)0x200521B8U)
#define FN_XTASK_GET_TICKS      ((fn_u32_void_t)0x200526ACU)

#define FN_NCM_CFG_SOCK         ((fn_ncm_cfg_sock_t)0x2008BD98U)
#define FN_NCM_CONNECT_HOST     ((fn_ncm_connect_t)0x2008BE04U) /* embeds host 192.168.2.99 */

#define FN_FR_SOCKET            ((fn_fr_socket_t)0x200B3984U)
#define FN_FR_CREATE_SET        ((fn_fr_create_set_t)0x200B3AB0U)
#define FN_FR_DELETE_SET        ((fn_fr_delete_set_t)0x200B3B0CU)
#define FN_FR_FD_SET            ((fn_fr_fd_set_t)0x200B3B28U)
#define FN_FR_FD_CLR            ((fn_fr_fd_clr_t)0x200B3B90U)
#define FN_FR_FD_ISSET          ((fn_fr_fd_isset_t)0x200B3BF8U)
#define FN_FR_SELECT            ((fn_fr_select_t)0x200B3C4CU)
#define FN_FR_CLOSE             ((fn_fr_close_t)0x200B428CU)
#define FN_FR_SETSOCKOPT        ((fn_fr_setsockopt_t)0x200B4490U)
#define FN_FR_RECV              ((fn_fr_recv_t)0x200B4EACU)
#define FN_FR_SEND              ((fn_fr_send_t)0x200B51B8U)

#define FN_DCACHE_CLEAN         ((fn_dcache_clean_t)0x20082CD0U)
#define FN_MFC_JPEGDEC          ((fn_mfc_jpegdec_t)0x200C507CU)
#define FN_MFC_INIT             ((fn_mfc_init_t)0x200C527CU)
#define FN_MFC_UNINIT           ((fn_mfc_uninit_t)0x200C5384U)

#define FN_LCD_SET_SYNC         ((fn_lcd_sync_t)0x200633BCU)
#define FN_LCD_SET_SIZE         ((fn_lcd_size_t)0x200634E0U)
#define FN_LCD_SET_FMT          ((fn_lcd_fmt_t)0x2006355CU)
#define FN_LCD_ENABLE           ((fn_lcd_enable_t)0x200635ECU)
#define FN_LCD_COEFF_ENABLE     ((fn_lcd_enable_t)0x2006365CU)
#define FN_LCD_SET_POS          ((fn_lcd_pos_t)0x200636CCU)
#define FN_LCD_SET_YADDR        ((fn_lcd_addr_t)0x20063754U)
#define FN_LCD_SET_UADDR        ((fn_lcd_addr_t)0x200637A8U)
#define FN_LCD_SET_VADDR        ((fn_lcd_addr_t)0x200637FCU)
#define FN_LCD_SET_MULT_COEF    ((fn_lcd_addr_t)0x20063850U)
#define FN_LCD_SET_YUV420_MODE  ((fn_lcd_yuv420_t)0x20063948U)
#define FN_LCD_WAIT_VSYNC       ((fn_lcd_vsync_t)0x20063A20U)

#define REG_LCD_BLENDING_CFG    (*(volatile uint32_t *)0x7100008CU)

#define FN_VBUF_LOCK            ((fn_vbuf_lock_t)0x20070990U)
#define FN_VBUF_UNLOCK          ((fn_vbuf_unlock_t)0x200709A8U)
#define FN_VBUF_GET_FREE        ((fn_vbuf_get_free_t)0x200709BCU)
#define FN_VBUF_SET_DISPLAY     ((fn_vbuf_set_disp_t)0x20070A3CU)
#define FN_VBUF_RELEASE         ((fn_vbuf_release_t)0x20070AD0U)
#define FN_FB_GET_BASE          ((fn_u32_void_t)0x20063C14U)
#define FN_FB_PUSH_READY        ((fn_fb_push_t)0x2006334CU)

/* Shared 96-byte control block in verified RW DDR (0x2028C000, outside 12 KiB RX code cave) */
typedef struct {
    volatile uint32_t mode;        /* +0x00: 0=off, 1=rect cutout, 2=luma-key black cutout */
    volatile uint32_t x;           /* +0x04 */
    volatile uint32_t y;           /* +0x08 */
    volatile uint32_t w;           /* +0x0C */
    volatile uint32_t h;           /* +0x10 */
    volatile uint32_t thresh;      /* +0x14: luma-key threshold for mode 2 (1..255, default 24) */
    volatile uint32_t restore_cnt; /* +0x18: >0 force alpha=0xFF on next N AWTK flushes */
    volatile uint32_t allow_disp;  /* +0x1C: 0=disallowed (boot default), 1=allowed */
    volatile uint32_t cur_page;    /* +0x20: current OEM subpage index (0..15) */
    volatile uint32_t page_inited; /* +0x24: 1 once first subpage read */
    volatile uint32_t hist_len;    /* +0x28: number of presses stored in sliding window (0..5) */
    volatile uint32_t toggle_tick; /* +0x2C: tick of last allow_disp toggle */
    volatile uint32_t toggle_cnt;  /* +0x30: total allow_disp toggles */
    volatile uint32_t hist_t[5];   /* +0x34..+0x47: timestamps of last 5 page presses */
    volatile uint8_t  hist_p[5];   /* +0x48..+0x4C: page IDs of last 5 page presses */
    volatile uint8_t  pad[3];
    volatile uint32_t splash_req;  /* +0x50: 1 when allow_disp transitioned 0->1 */
    volatile uint32_t video_state; /* +0x54: 0=OEM, 1=splash, 2=full, 3=PiP, 4=HUD */
    volatile uint32_t last_fb;     /* +0x58: most recently pushed valid AWTK L1 FB VA */
    volatile uint32_t fb_push_seq; /* +0x5C: monotonic counter incremented after each FB push */
    /* v15: AWTK-context cutout timing, accumulated per telemetry window (reset by vid task) */
    volatile uint32_t cut_ms_acc;  /* sum ms spent inside apply_cutout_to_fb (hook context) */
    volatile uint32_t cut_push_acc;/* count of hook cutout runs in window */
    volatile uint32_t cut_max_ms;  /* worst single cutout run (ms) */
} cutout_ctrl_t;

#define PAGE_BURST_TOTAL_TICKS  2500U /* Total window from 1st to 5th press <= 2.5 s */
#define PAGE_BURST_COOLDOWN     1000U /* 1.0 s cooldown after toggle against extra 6th press */
#define PAGE_BURST_STEPS        5U    /* 5 presses = 1 full cycle on 5-page cluster */
#define PAGE_BURST_MIN_UNIQUE   5U    /* Must visit all 5 distinct pages in the 5-press cycle */

#define G_CUTOUT                ((cutout_ctrl_t *)0x20284000U)
#define FB_STRIDE_PIX           1280U
#define FB_HEIGHT_PIX           480U
#define FB_BYTES                (FB_STRIDE_PIX * FB_HEIGHT_PIX * 4U) /* 0x258000 */

/* mode-2 (luma-key) sub-regions, measured on the Q100 original layer1 capture:
 *  - PRND block x538..745 y59..84: dim R/N/D letters peak at maxRGB 81 while the
 *    local background stays <= 69, so a lower threshold (70) inside the box keeps them;
 *  - original centre car model (>=90 bbox x580..675 y332..408): force-transparent so the
 *    SR background's own self car is visible instead of stacking two cars. */
#define M2_PRND_X0              528U
#define M2_PRND_X1              756U
#define M2_PRND_Y0              50U
#define M2_PRND_Y1              94U
#define M2_PRND_TH              70U
#define M2_CAR_X0               578U
#define M2_CAR_X1               690U
#define M2_CAR_Y0               326U
#define M2_CAR_Y1               422U

/* v4 OEM ADAS-scene zone knockout (supersedes the v3 lane-line bands).
 * The OEM cluster paints its whole ADAS scene on layer1 inside the radar_D / radar_R views
 * (both at abs (436,114) 449x366) and their children, all from driving_page.bin geometry:
 *   ADAS_LaneL/LaneR    (487,200)-(620,480) / (661,200)-(794,480)   lane lines
 *   ADAS_TgtType*       cars/trucks/riders/walkers/cones: x 609..671, y 176..270
 *   ADAS_TimeGap / TimeGapCar (590..691, 271..338) / (617..663, 220..270)
 *   radar_D1..D12/R1..R12 distance bars   x 551..729, y 142..458
 *   NomCar + door/light/brake parts        (586..695, 299..434)
 *   ADAS_DrvDir* (536..792, 119..180), DTLC (575..706, 374..394), RCW (583..696, 400..431),
 *   ADAS_CtrlVeh (551..729, 278..432), DrivingBg_Lane static road (460..820, 200..477)
 * -> union bbox (484..796, 114..480). Wipe the whole zone (alpha=0) so none of the OEM ADAS
 * graphics overlays the SR background.  Chosen rect (464..800, 114..480) clears all of it and
 * keeps clear of neighbours: subpage1 ends x=440, BgDrivingAdorn_R starts x=836, icon rows
 * end y=92.  Side effect: centre popup texts (ADAS_Popups y191..239, Motormeter_Popups y284..332,
 * VehModInfo/Log_Popups y420..468 - e.g. "充电线已连接") also live in this rect and are hidden. */
#define M2_ADAS_X0              464U
/* v12: 800 -> 868. The OEM traffic-light icon (ADAS_TrafficLight, abs 788..866 x 144..174 per
 * raw/ui/driving_page.bin) sat right on the old x=800 edge, so only its first 12 px were wiped
 * and the orange OEM traffic light stayed visible next to the SR one (user photo 2026-12-28
 * evening).  Widening to 868 removes it; the next OEM widget on that row is ADAS_RoadLimitSpeed
 * at x=905, and the only things in 800..868 are BgDrivingAdorn_R's left strip (bg only, no
 * content in the night capture). */
#define M2_ADAS_X1              868U
#define M2_ADAS_Y0              114U
#define M2_ADAS_Y1              480U

/* 2026-12-31: seatbelt reminder icons (ICON_SeatBelt x212..251, ICON_SeatBelt2 x260..299,
 * y8..47).  Clear them by their OEM icon silhouettes only when the red icon is actually
 * present; never clear a bounding rectangle, because when Bg_MaskAlarm (top 60 px alarm
 * mask) is visible a rectangular clear punches a visible square hole in it. */

/* v5/v7: keep the OEM centre popup (text + bubble background) inside the wiped ADAS zone.
 * OEM popup widgets (all x 484..796, h 48): ADAS_Popups y191..239, Motormeter_Popups y284..332
 * ("充电线已连接"), VehModInfo_Popups / Log_Popups y420..468.
 * v5 kept bluish-white AA text only (maxRGB>=110, B-R 12..29, G-R 4..8) and keyed the dim
 * rounded bubble fill (maxRGB 85..92, B-R 32..36, G-R 2..7) away - user could not read the white
 * text on the SR background (v6 feedback) -> v7 restores the bubble.
 * v6 also leaked the top 11 px of the OEM "walker" ADAS icon through the text colour window in
 * band A (grey pixels happen to fall inside 11<=B-R<=45, 4<=G-R<=22).
 * v7 rule per band: first scan the band; if it contains a real popup bubble (>=300 fill pixels:
 * mx>=80, 22<=B-R<=50, 0<=G-R<=15) keep the bubble fill + text window pixels.  If a band has
 * no bubble (e.g. band A when only the walker icon is there) the whole band is wiped, which
 * removes the leftover icon fragment.  Threshold 300 vs measured: bubble band 14154 px,
 * band A icon 16 px. */
#define M2_POP_X0               484U
#define M2_POP_X1               796U
#define M2_POP_Y0A              191U
#define M2_POP_Y1A              239U
#define M2_POP_Y0B              284U
#define M2_POP_Y1B              332U
#define M2_POP_Y0C              420U
#define M2_POP_Y1C              468U
#define M2_POP_BR_MIN           11
#define M2_POP_BR_MAX           45
#define M2_POP_GR_MIN           4
#define M2_POP_GR_MAX           22
#define M2_POP_FILL_MX          80U
#define M2_POP_FILL_BR_MIN      22
#define M2_POP_FILL_BR_MAX      50
#define M2_POP_FILL_GR_MIN      0
#define M2_POP_FILL_GR_MAX      15
#define M2_POP_BUBBLE_MIN_PX    300U
#define M2_POP_TEXT_MIN_PX      100U /* v10: text-pixel count that means a popup is really shown */
/* v12: the v10 text-colour window (mx>=th=110, B-R 11..45, G-R 4..22) also matches dim bluish
 * ADAS-scene edge pixels (e.g. the OEM car-model / lane rim at mx 110..140), so while the ADAS
 * scene was on screen band B collected >=100 "text" pixels and an EMPTY solid bubble showed up
 * (user photo 2026-12-28 evening).  Real popup glyphs are near-white: measured "充电线已连接"
 * on layer1: 844 px with mx>=150 (543 px with mx>=150 + tighter chroma), while a no-popup
 * layer1 (P gear capture 19:30, car model edge only) has max mx 112 in band B -> 0 px.
 * So require mx >= 150 for a pixel to count as popup text. */
#define M2_POP_TEXT_MIN_MX      150U

/* v8: the OEM popup bubble is semi-transparent (the SR road/lane lines shine through it, user saw
 * stripes in it).  Replace the bubble background with a solid theme-coloured rounded rectangle
 * (measured bubble fill median (54,57,88), page bg (36,40,70)) and keep the OEM text pixels on top. */
#define M2_POP_RADIUS           12U
#define M2_POP_SOLID_R          54U
#define M2_POP_SOLID_G          58U
#define M2_POP_SOLID_B          88U

/* v6: keep the OEM bottom-left battery gauge widget (green bar + dark "49%" text + grey plate).
 * Measured on layer1_now2: widget bbox (68..175, 427..468).  Plate/green maxRGB>=60, the dark
 * percentage text maxRGB<=30, while the OEM page background around it is ~55 - that background
 * is what the th=110 luma-key would otherwise clear, taking the dark text and the unfilled
 * half of the bar with it (user report: battery display clipped).  Inside this box keep the
 * plate/text pixels (mx>=60 || mx<=30) and still key out the in-between box background (31..59)
 * so the SR layer shows through around the widget instead of a hard rectangle. */
/* v13 (2026-12-29): display-window mode.  The host (q100_host --sf-portrait) now only paints a
 * centred portrait SR strip at x=406..874 of its 1280x480 canvas (feathered into the theme bg).
 * The user wants the area OUTSIDE that window to look like the ORIGINAL cluster background, so
 * outside the window we do NOT luma-key layer1 at all: alpha is forced opaque and the OEM AWTK
 * pixels (original background + gauges + text) stay exactly as the factory drew them.
 * Inside the window the v4..v12 keying/wipe/PRND/popup rules run unchanged.
 * M2_WIN_X0/X1 must match q100_host SF_PORT_X / SF_PORT_X+SF_PORT_W (406..874). */
/* v17 (2026-12-29): user asked to try full-screen SR again now that the driving stutter is fixed
 * (v16 cutout split).  Full-screen luma-key = the v4..v12 rule set over the WHOLE 1280x480 frame
 * (v13..v16 only ran them inside the 468-px portrait strip 406..874 and left the sides OEM).
 * The v16 row splits already collapse to "no opaque sides, key everything" with WIN = 0..1280. */
#define M2_WIN_X0               0U
#define M2_WIN_X1               1280U

#define M2_BATT_X0              68U
#define M2_BATT_X1              175U
#define M2_BATT_Y0              427U
#define M2_BATT_Y1              468U
#define M2_BATT_BG_MIN          31U
#define M2_BATT_BG_MAX          60U

/* v19 (2026-12-31): night-theme foreground preservation.
 * The v18 night rule was a plain luma key (mx < 110 -> alpha 0), which wiped the dark OEM
 * foreground along with the dark page background: the output-power dial arc (~(23,28,43), mx 34..55)
 * and the grey battery plate/percentage (mx 56..104) disappeared ("黑夜主题功率输出/胎压显示缺失背景,
 * 黑夜主题电池背景也有问题").  The day branch only clears the pale page background and keeps the
 * grey/arc/plate foreground, which is why the day theme looked complete.
 * Night page background is bluish-purple (b-r 15..36, mx 54..85).  Foreground classes:
 *   - bright text/icons: mx >= th (110), same as before;
 *   - dark dial arc: mx < 52, only inside the power-dial chevron box x220..410 y120..440
 *     (outside that box dark page gradients would otherwise leak as opaque noise);
 *   - neutral grey mid-tones (tire-pressure car/value graphics, dim labels): mx 64..109 && b-r <= 14;
 *     the night page background has b-r >= 15 almost everywhere, so this stays clean;
 *   - battery gauge box: keep the whole plate opaque (the old m2_batt_row keyed 31..59 and cut the
 *     plate's right edge/corners, leaving only the green bar and text floating on SR background). */
#define M2_NIGHT_ARC_X0         220U
#define M2_NIGHT_ARC_X1         410U
#define M2_NIGHT_ARC_Y0         120U
#define M2_NIGHT_ARC_Y1         440U
#define M2_NIGHT_ARC_MAX        52U
#define M2_NIGHT_GREY_MIN       64U
#define M2_NIGHT_GREY_BR        14

/* ---- q100 RAM globals (verified by static disassembly, 第六轮) ----
 * q100 vbuf slot table @0x2207DC38: 2 slots x 8 B {u32 addr; u32 state;}  (state: 0 free / 1 taken / 2 displayed)
 * F510S-only heap min/alloc/free counters and bootanim-done flag have no located q100 counterpart -> 0 / 1 in telemetry.
 */
#define REG_VBUF0_ADDR          (*(volatile uint32_t *)0x2207DC38U)
#define REG_VBUF0_STATE         (*(volatile uint32_t *)0x2207DC3CU)
#define REG_VBUF1_ADDR          (*(volatile uint32_t *)0x2207DC40U)
#define REG_VBUF1_STATE         (*(volatile uint32_t *)0x2207DC44U)

/* ---- Constants ---- */
#define FR_AF_INET              2
#define FR_SOCK_STREAM          1
#define FR_IPPROTO_TCP          6
#define FR_SO_RCVTIMEO          0
#define FR_SO_SNDTIMEO          1
#define FR_EV_READ              0x01U
#define FR_EV_EXCEPT            0x04U
#define FR_EV_ALL               0x0FU

#define XG10_PORT               10010U
#define XG11_VEH_PORT           10011U
#define XG10_MAGIC              0x30314758U /* "XG10" */
#define XG10_VERSION            1U

#define MSG_HELLO_TELEMETRY     0x01U
#define MSG_VEHICLE_STATE       0x02U
#define MSG_START_SESSION       0x10U
#define MSG_STOP_SESSION        0x11U
#define MSG_PING                0x12U
#define MSG_SET_GATE            0x14U
#define MSG_CAPTURE_REQ         0x15U
#define MSG_VIDEO_MJPEG         0x21U
#define MSG_ACK                 0x81U
#define MSG_CAPTURE_DATA        0x82U

#define SET_GATE_MAGIC          0x00CCFFEEU

#define FLAG_WANT_ACK           0x0004U

#define CAP_TELEM               0x00000001U
#define CAP_HW_MJPEG_FULLSCREEN 0x00000002U
#define CAP_PIP_AND_BLEND       0x00000004U
#define CAP_PAGE_GESTURE_GATE   0x00000008U
#define CAP_VEH_10011           0x00000010U
#define CAP_SPLASH_WATERMARK    0x00000020U
#define CAP_HOST_GATE_CTRL      0x00000040U
#define CAP_FB_CAPTURE          0x00000080U

#define CAPTURE_CHUNK_ROWS      4U
#define CAPTURE_TOTAL_CHUNKS    120U
#define CAPTURE_TIMEOUT_TICKS   2500U
#define CAPTURE_FLAG_REFRESHED  0x0001U

#define VEH_POLL_TICKS          50U    /* 20 Hz max change-push rate */
#define VEH_HEARTBEAT_TICKS     1000U  /* 1.0 s heartbeat when static */

#define START_FLAG_SET_BLEND    0x01U

#define ERR_DISALLOWED          10U

typedef struct __attribute__((packed)) {
    uint16_t x;
    uint16_t y;
    uint8_t  keep_layer1;
    uint8_t  l1_alpha;
    uint8_t  l0_alpha;
    uint8_t  flags;
    uint32_t blend_reg;
} xg10_start_cfg_t; /* 12 B */

typedef struct __attribute__((packed)) {
    uint32_t magic;       /* SET_GATE_MAGIC (0x00CCFFEE) */
    uint8_t  enable;      /* 0=disable, 1=enable */
    uint8_t  play_splash; /* 0=direct, 1=play 2s dark/light Style A splash first */
    uint16_t reserved;
} xg10_set_gate_t; /* 8 B */

#define ERR_OK                  0U
#define ERR_UNSUPPORTED         2U
#define ERR_BUSY                3U
#define ERR_NO_SESSION          4U
#define ERR_OOM                 5U
#define ERR_MFC_INIT            6U
#define ERR_BAD_FRAME           7U
#define ERR_DECODE_FAIL         8U
#define ERR_VBUF_BUSY           9U

#define MFC_FMT_JPEG            0x6E
#define MFC_OUT_YUV420SP        0x00020001U

#define MAX_JPEG_SIZE           393216U /* 384 KB */
#define JPEG_ALIGN              64U
#define WATCHDOG_TICKS          3000U   /* 3.0 s without frame or PING -> restore layer 1 */
#define TELEM_PERIOD_TICKS      2000U   /* 2.0 s telemetry */

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t  version;
    uint8_t  msg_type;
    uint16_t flags;
    uint32_t seq;
    uint32_t payload_len;
    uint32_t crc32;
} xg10_hdr_t; /* 20 B */

typedef struct __attribute__((packed)) {
    uint16_t screen_w;
    uint16_t screen_h;
    uint32_t caps;
    uint32_t free_heap;
    uint32_t min_ever_heap;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t uptime_ticks;
    uint32_t vbuf0_addr;
    uint32_t vbuf0_state;
    uint32_t vbuf1_addr;
    uint32_t vbuf1_state;
    uint32_t reconnects;
    uint32_t decoded_frames; /* backward-compatible slot with Phase 2 rx_frames */
    uint8_t  anim_done;
    uint8_t  active_mode;    /* 0=idle, 1=session_ready, 2=display_on */
    uint16_t err_frames;
} xg10_telemetry_t; /* 56 B */

typedef struct __attribute__((packed)) {
    uint8_t  req_type;
    uint8_t  err_code;
    uint16_t reserved;
    uint32_t free_heap;
    uint32_t min_ever_heap;
    uint32_t uptime_ticks;
} xg10_ack_t; /* 16 B */

typedef struct __attribute__((packed)) {
    uint16_t chunk_idx;  /* 0..119 */
    uint16_t chunk_y;    /* start row: 0, 4, 8, ..., 476 */
    uint16_t chunk_rows; /* fixed 4 rows */
    uint16_t flags;      /* bit 0: CAPTURE_FLAG_REFRESHED */
} xg10_capture_chunk_t; /* 8 B */

typedef struct {
    uint32_t tx_seq;
    uint32_t reconnects;
    uint32_t decoded_frames;
    uint16_t err_frames;
    uint8_t  session_active;
    uint8_t  display_on;
    uint32_t last_activity_tick;
    uint32_t last_telem_tick;
    void    *mfc_handle;
    void    *jpg_raw;
    uint8_t *jpg_buf;
    uint32_t last_disp_buf;
    uint32_t disp_w;
    uint32_t disp_h;
    uint16_t win_x;
    uint16_t win_y;
    uint8_t  keep_layer1;
    uint8_t  l1_alpha;
    uint8_t  l0_alpha;
    uint8_t  set_blend;
    uint8_t  blend_saved;
    uint8_t  pad[3];
    uint32_t req_blend_reg;
    uint32_t saved_blend_reg;
    uint32_t last_rep_allow;
    uint32_t last_rep_page;
    /* v14 (2026-12-29): per-telemetry-window timing accumulators (ticks=ms) */
    uint32_t acc_idle_ms;     /* time blocked in FR_SELECT waiting for data */
    uint32_t acc_rx_ms;       /* time in FR_RECV copying payload */
    uint32_t acc_dec_ms;      /* time in decode_and_display_mjpeg */
    uint32_t acc_max_dec_ms;  /* worst single decode in window */
    /* v15: split decode wall-time into hardware MFC decode vs LCD vsync wait */
    uint32_t acc_mfc_ms;      /* time inside FN_MFC_JPEGDEC (sum) */
    uint32_t acc_vsync_ms;    /* time inside FN_LCD_WAIT_VSYNC (sum) */
} vid_state_t;

static void vid10010_task(void *param);

static void zero_bytes(uint8_t *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        dst[i] = 0;
    }
}

static int32_t send_all(int32_t sock, const uint8_t *buf, uint32_t len) {
    uint32_t sent = 0;
    while (sent < len) {
        int32_t r = FN_FR_SEND(sock, buf + sent, len - sent, 0);
        if (r <= 0) {
            return r;
        }
        sent += (uint32_t)r;
    }
    return (int32_t)sent;
}

static int32_t send_telemetry(int32_t sock, vid_state_t *st) {
    struct __attribute__((packed)) {
        xg10_hdr_t       hdr;
        xg10_telemetry_t body;
    } pkt;

    pkt.hdr.magic       = XG10_MAGIC;
    pkt.hdr.version     = XG10_VERSION;
    pkt.hdr.msg_type    = MSG_HELLO_TELEMETRY;
    pkt.hdr.flags       = 0;
    pkt.hdr.seq         = ++st->tx_seq;
    pkt.hdr.payload_len = (uint32_t)sizeof(xg10_telemetry_t);
    pkt.hdr.crc32       = 0;

    pkt.body.screen_w       = 1280U;
    pkt.body.screen_h       = 480U;
    pkt.body.caps           = CAP_TELEM | CAP_HW_MJPEG_FULLSCREEN | CAP_PIP_AND_BLEND |
                              CAP_PAGE_GESTURE_GATE | CAP_VEH_10011 | CAP_SPLASH_WATERMARK |
                              CAP_HOST_GATE_CTRL | CAP_FB_CAPTURE;
    pkt.body.free_heap      = FN_XPORT_GET_FREE_HEAP();
    pkt.body.min_ever_heap  = G_CUTOUT->cut_ms_acc;   /* v15: AWTK cutout ms in window (was N/A) */
    pkt.body.alloc_count    = G_CUTOUT->cut_push_acc; /* v15: AWTK cutout push count in window */
    pkt.body.free_count     = G_CUTOUT->cut_max_ms;   /* v15: worst single cutout ms in window */
    pkt.body.uptime_ticks   = FN_XTASK_GET_TICKS();
    pkt.body.vbuf0_addr     = st->acc_mfc_ms;         /* v15: FN_MFC_JPEGDEC ms in window (was REG_VBUF0_ADDR) */
    pkt.body.vbuf0_state    = st->acc_idle_ms;        /* v14: rx idle-wait ms in window (was REG_VBUF0_STATE) */
    pkt.body.vbuf1_addr     = st->acc_vsync_ms;       /* v15: FN_LCD_WAIT_VSYNC ms in window (was REG_VBUF1_ADDR) */
    pkt.body.vbuf1_state    = st->acc_dec_ms;         /* v14: decode+display ms in window (was REG_VBUF1_STATE) */
    pkt.body.reconnects     = st->reconnects;
    pkt.body.decoded_frames = st->decoded_frames;
    pkt.body.anim_done      = (uint8_t)((st->acc_max_dec_ms > 250U) ? 250U : st->acc_max_dec_ms); /* v14: max single decode ms in window */
    {
        uint8_t base_mode = st->display_on ? 2U : (st->session_active ? 1U : 0U);
        uint8_t pg = (uint8_t)(G_CUTOUT->cur_page & 0x0FU);
        uint8_t allow = (G_CUTOUT->allow_disp != 0U) ? 0x80U : 0U;
        pkt.body.active_mode = (uint8_t)(base_mode | (pg << 3U) | allow);
    }
    pkt.body.err_frames     = st->err_frames;

    return send_all(sock, (const uint8_t *)&pkt, (uint32_t)sizeof(pkt));
}

typedef struct __attribute__((packed)) {
    xg10_hdr_t hdr;
    xg10_ack_t body;
} xg10_ack_pkt_t;

static void fill_ack_pkt(xg10_ack_pkt_t *pkt, uint32_t seq, uint8_t req_type, uint8_t err_code) {
    pkt->hdr.magic          = XG10_MAGIC;
    pkt->hdr.version        = XG10_VERSION;
    pkt->hdr.msg_type       = MSG_ACK;
    pkt->hdr.flags          = 0U;
    pkt->hdr.seq            = seq;
    pkt->hdr.payload_len    = (uint32_t)sizeof(xg10_ack_t);
    pkt->hdr.crc32          = 0U;
    pkt->body.req_type      = req_type;
    pkt->body.err_code      = err_code;
    pkt->body.reserved      = 0U;
    pkt->body.free_heap     = FN_XPORT_GET_FREE_HEAP();
    pkt->body.min_ever_heap = 0U;
    pkt->body.uptime_ticks  = FN_XTASK_GET_TICKS();
}

static int32_t send_ack(int32_t sock, uint32_t seq, uint8_t req_type, uint8_t err_code) {
    xg10_ack_pkt_t pkt;
    fill_ack_pkt(&pkt, seq, req_type, err_code);
    return send_all(sock, (const uint8_t *)&pkt, (uint32_t)sizeof(pkt));
}

static int32_t is_valid_fb_pool(uint32_t base, uint32_t fb_addr) {
    if (base < 0x20000000U || base > (0x24000000U - 3U * FB_BYTES)) {
        return 0;
    }
    return (fb_addr == base ||
            fb_addr == (base + FB_BYTES) ||
            fb_addr == (base + 2U * FB_BYTES)) ? 1 : 0;
}

/* v17: NEON (cortex-a7, hand-written ARM asm, no arm_neon.h) versions of the per-push
 * luma-key passes.  v16 measured cutmax 16..19 ms per AWTK push even inside the 468-px strip;
 * full-screen SR puts the same rules back on all 1280x480 px (614k px), so every pass is
 * vectorised: threshold key (8 px/iter), OR/wipe (4 px/iter), popup-text probe (8 px/iter,
 * same predicate as v10), day rule (8 px/iter).  AAPCS: d8-d15 preserved where used. */
extern void m2_opaque_row_asm(uint32_t *row, uint32_t x0, uint32_t x1);
extern void m2_clear_alpha_row_asm(uint32_t *row, uint32_t x0, uint32_t x1);
extern void m2_day_row_asm(uint32_t *row, uint32_t x0, uint32_t x1);
extern void m2_night_row_asm(uint32_t *row, uint32_t x0, uint32_t x1, uint32_t th);
extern void m2_thresh_row_asm(uint32_t *row, uint32_t x0, uint32_t x1, uint32_t th);
extern uint32_t pop_band_has_text_asm(const uint32_t *fb, uint32_t y0, uint32_t y1, uint32_t th);

_Static_assert(M2_POP_X0 == 484U && M2_POP_X1 == 796U, "asm pop probe expects x 484..796 (39x8 px)");
_Static_assert(M2_POP_TEXT_MIN_PX == 100U, "asm pop probe expects threshold 100");

static void m2_opaque_row(uint32_t *row, uint32_t x0, uint32_t x1) {
    m2_opaque_row_asm(row, x0, x1);
}
static void m2_clear_alpha_row(uint32_t *row, uint32_t x0, uint32_t x1) {
    m2_clear_alpha_row_asm(row, x0, x1);
}
static void m2_day_row(uint32_t *row, uint32_t x0, uint32_t x1) {
    m2_day_row_asm(row, x0, x1);
}
static void m2_night_row(uint32_t *row, uint32_t x0, uint32_t x1, uint32_t th) {
    /* v20: plain luma key (mx < th -> alpha 0).  v19's neutral-grey midtone exemption kept the
     * night theme's diamond background facets opaque, so the SR scene was blocked outside the
     * ADAS rect.  Dark foreground is restored explicitly (arc box / battery plate / PRND / popup). */
    m2_thresh_row_asm(row, x0, x1, th);
}
static uint32_t pop_band_has_text(const uint32_t *fb, uint32_t y0, uint32_t y1, uint32_t th) {
    return pop_band_has_text_asm(fb, y0, y1, th);
}
/* v19/v20 night-arc restore removed in v22: the day-template mask now restores the full arc. */
/* v19: restore PRND letters after the night row key (same mx>=70 rule as the old PRND box). */
static void m2_night_prnd_restore_row(uint32_t *row, uint32_t x0, uint32_t x1) {
    for (uint32_t x = x0; x < x1; x++) {
        uint32_t px = row[x];
        uint32_t b = px & 0xFFU;
        uint32_t g = (px >> 8) & 0xFFU;
        uint32_t r = (px >> 16) & 0xFFU;
        uint32_t mx = r;
        if (g > mx) { mx = g; }
        if (b > mx) { mx = b; }
        if (mx >= M2_PRND_TH) {
            row[x] = px | 0xFF000000U;
        } else {
            row[x] = px & 0x00FFFFFFU;
        }
    }
}

__asm__(
".syntax unified\n"
".fpu neon\n"
".text\n"

/* void m2_opaque_row_asm(uint32_t *row, uint32_t x0, uint32_t x1) : p[i] |= 0xFF000000 */
".align 2\n"
".type m2_opaque_row_asm, %function\n"
"m2_opaque_row_asm:\n"
"    add   r0, r0, r1, lsl #2\n"
"    sub   r2, r2, r1\n"
"    cmp   r2, #0\n"
"    bxle  lr\n"
"    mov   r3, #0xFF000000\n"
"    vdup.32 q1, r3\n"
"    lsr   r12, r2, #2\n"
"    cmp   r12, #0\n"
"    beq   .Lq17_op_tail\n"
".Lq17_op_loop:\n"
"    vld1.32 {q0}, [r0]\n"
"    vorr    q0, q0, q1\n"
"    vst1.32 {q0}, [r0]!\n"
"    subs    r12, r12, #1\n"
"    bne     .Lq17_op_loop\n"
".Lq17_op_tail:\n"
"    and   r2, r2, #3\n"
"    cmp   r2, #0\n"
"    bxeq  lr\n"
".Lq17_op_tloop:\n"
"    ldr   r3, [r0]\n"
"    orr   r3, r3, #0xFF000000\n"
"    str   r3, [r0], #4\n"
"    subs  r2, r2, #1\n"
"    bne   .Lq17_op_tloop\n"
"    bx    lr\n"

/* void m2_clear_alpha_row_asm(uint32_t *row, uint32_t x0, uint32_t x1) : p[i] &= 0x00FFFFFF */
".align 2\n"
".type m2_clear_alpha_row_asm, %function\n"
"m2_clear_alpha_row_asm:\n"
"    add   r0, r0, r1, lsl #2\n"
"    sub   r2, r2, r1\n"
"    cmp   r2, #0\n"
"    bxle  lr\n"
"    mvn   r3, #0xFF000000\n"
"    vdup.32 q1, r3\n"
"    lsr   r12, r2, #2\n"
"    cmp   r12, #0\n"
"    beq   .Lq17_cl_tail\n"
".Lq17_cl_loop:\n"
"    vld1.32 {q0}, [r0]\n"
"    vand    q0, q0, q1\n"
"    vst1.32 {q0}, [r0]!\n"
"    subs    r12, r12, #1\n"
"    bne     .Lq17_cl_loop\n"
".Lq17_cl_tail:\n"
"    and   r2, r2, #3\n"
"    cmp   r2, #0\n"
"    bxeq  lr\n"
".Lq17_cl_tloop:\n"
"    ldr   r3, [r0]\n"
"    bic   r3, r3, #0xFF000000\n"
"    str   r3, [r0], #4\n"
"    subs  r2, r2, #1\n"
"    bne   .Lq17_cl_tloop\n"
"    bx    lr\n"

/* void m2_thresh_row_asm(row, x0, x1, th) : if max(r,g,b) < th -> alpha=0   (th <= 255) */
".align 2\n"
".type m2_thresh_row_asm, %function\n"
"m2_thresh_row_asm:\n"
"    add   r0, r0, r1, lsl #2\n"
"    sub   r2, r2, r1\n"
"    cmp   r2, #0\n"
"    bxle  lr\n"
"    vdup.8 d16, r3\n"
"    lsr   r12, r2, #3\n"
"    cmp   r12, #0\n"
"    beq   .Lq17_th_tail\n"
".Lq17_th_loop:\n"
"    vld4.8 {d0-d3}, [r0]\n"
"    vmax.u8 d4, d0, d1\n"
"    vmax.u8 d4, d4, d2\n"
"    vcgt.u8 d5, d16, d4\n"
"    vbic.i8 d3, d3, d5\n"
"    vst4.8 {d0-d3}, [r0]!\n"
"    subs    r12, r12, #1\n"
"    bne     .Lq17_th_loop\n"
".Lq17_th_tail:\n"
"    and   r2, r2, #7\n"
"    cmp   r2, #0\n"
"    bxeq  lr\n"
".Lq17_th_tloop:\n"
"    ldr   r12, [r0]\n"
"    and   r1, r12, #0xFF\n"
"    cmp   r1, r3\n"
"    bge   .Lq17_th_next\n"
"    ubfx  r1, r12, #8, #8\n"
"    cmp   r1, r3\n"
"    bge   .Lq17_th_next\n"
"    ubfx  r1, r12, #16, #8\n"
"    cmp   r1, r3\n"
"    bge   .Lq17_th_next\n"
"    bic   r12, r12, #0xFF000000\n"
"    str   r12, [r0]\n"
".Lq17_th_next:\n"
"    add   r0, r0, #4\n"
"    subs  r2, r2, #1\n"
"    bne   .Lq17_th_tloop\n"
"    bx    lr\n"

/* void m2_day_row_asm(row, x0, x1) : clear alpha where b>=240 && b-r>=15 */
".align 2\n"
".type m2_day_row_asm, %function\n"
"m2_day_row_asm:\n"
"    add   r0, r0, r1, lsl #2\n"
"    sub   r2, r2, r1\n"
"    cmp   r2, #0\n"
"    bxle  lr\n"
"    mov   r3, #240\n"
"    vdup.8 d24, r3\n"
"    mov   r3, #15\n"
"    vdup.16 q11, r3\n"
"    lsr   r12, r2, #3\n"
"    cmp   r12, #0\n"
"    beq   .Lq17_dy_tail\n"
".Lq17_dy_loop:\n"
"    vld4.8 {d0-d3}, [r0]\n"
"    vmovl.u8 q8, d0\n"
"    vmovl.u8 q9, d2\n"
"    vsub.s16 q10, q8, q9\n"
"    vcge.s16 q10, q10, q11\n"
"    vcge.u8  d25, d0, d24\n"
"    vmovl.u8 q13, d25\n"
"    vand q10, q10, q13\n"
"    vmovn.i16 d25, q10\n"
"    vbic.i8 d3, d3, d25\n"
"    vst4.8 {d0-d3}, [r0]!\n"
"    subs    r12, r12, #1\n"
"    bne     .Lq17_dy_loop\n"
".Lq17_dy_tail:\n"
"    and   r2, r2, #7\n"
"    cmp   r2, #0\n"
"    bxeq  lr\n"
".Lq17_dy_tloop:\n"
"    ldr   r12, [r0]\n"
"    and   r1, r12, #0xFF\n"
"    cmp   r1, #240\n"
"    blo   .Lq17_dy_next\n"
"    ubfx  r3, r12, #16, #8\n"
"    add   r3, r3, #15\n"
"    cmp   r1, r3\n"
"    blo   .Lq17_dy_next\n"
"    bic   r12, r12, #0xFF000000\n"
"    str   r12, [r0]\n"
".Lq17_dy_next:\n"
"    add   r0, r0, #4\n"
"    subs  r2, r2, #1\n"
"    bne   .Lq17_dy_tloop\n"
"    bx    lr\n"

/* void m2_night_row_asm(row, x0, x1, th) : v19 night-theme key (keep foreground, clear dark page).
 * Clear alpha only when mx < th AND NOT(mx>=64 && b-r<=14).  mx>=th (text/icons) stays opaque;
 * neutral grey midtones (mx 64..109, b-r<=14) stay opaque; everything else (bluish page bg) clears.
 * Signed b-r compare happens in 16-bit lanes. 8 px/iter; tail scalar. */
".align 2\n"
".type m2_night_row_asm, %function\n"
"m2_night_row_asm:\n"
"    add   r0, r0, r1, lsl #2\n"
"    sub   r2, r2, r1\n"
"    cmp   r2, #0\n"
"    bxle  lr\n"
"    push  {r4, lr}\n"
"    vdup.8 d28, r3\n"
"    mov   r12, #64\n"
"    vdup.8 d29, r12\n"
"    mov   r12, #14\n"
"    vdup.16 q12, r12\n"
"    lsr   r12, r2, #3\n"
"    cmp   r12, #0\n"
"    beq   .Lq19_nt_tail\n"
".Lq19_nt_loop:\n"
"    vld4.8 {d0-d3}, [r0]\n"
"    vmax.u8 d4, d0, d1\n"
"    vmax.u8 d4, d4, d2\n"
"    vcgt.u8 d5, d28, d4\n"
"    vcge.u8 d6, d4, d29\n"
"    vmovl.u8 q8, d0\n"
"    vmovl.u8 q9, d2\n"
"    vsub.s16 q10, q8, q9\n"
"    vmovl.u8 q11, d6\n"
"    vcgt.s16 q13, q10, q12\n"
"    vbic.i16 q11, q11, q13\n"
"    vmovn.i16 d7, q11\n"
"    vbic.i8 d5, d5, d7\n"
"    vbic.i8 d3, d3, d5\n"
"    vst4.8 {d0-d3}, [r0]!\n"
"    subs  r12, r12, #1\n"
"    bne   .Lq19_nt_loop\n"
".Lq19_nt_tail:\n"
"    and   r2, r2, #7\n"
"    cmp   r2, #0\n"
"    beq   .Lq19_nt_done\n"
".Lq19_nt_tloop:\n"
"    ldr   r12, [r0]\n"
"    and   r1, r12, #0xFF\n"
"    ubfx  lr, r12, #8, #8\n"
"    cmp   lr, r1\n"
"    movhi r1, lr\n"
"    ubfx  r4, r12, #16, #8\n"
"    cmp   r4, r1\n"
"    movhi r1, r4\n"
"    cmp   r1, r3\n"
"    bhs   .Lq19_nt_next\n"
"    cmp   r1, #64\n"
"    blo   .Lq19_nt_clear\n"
"    and   lr, r12, #0xFF\n"
"    sub   lr, lr, r4\n"
"    cmp   lr, #14\n"
"    bgt   .Lq19_nt_clear\n"
"    b     .Lq19_nt_next\n"
".Lq19_nt_clear:\n"
"    bic   r12, r12, #0xFF000000\n"
"    str   r12, [r0]\n"
".Lq19_nt_next:\n"
"    add   r0, r0, #4\n"
"    subs  r2, r2, #1\n"
"    bne   .Lq19_nt_tloop\n"
".Lq19_nt_done:\n"
"    pop   {r4, pc}\n"

/* uint32_t pop_band_has_text_asm(fb, y0, y1, th) : v10 predicate, 8 px/iter, stops at 100 hits */
".align 2\n"
".type pop_band_has_text_asm, %function\n"
"pop_band_has_text_asm:\n"
"    cmp   r2, r1\n"
"    movle r0, #0\n"
"    bxle  lr\n"
"    push  {r4-r8, lr}\n"
"    vpush {d8-d15}\n"
"    mov   r4, #150\n"
"    cmp   r3, r4\n"
"    movlo r3, r4\n"
"    mov   r4, #255\n"
"    cmp   r3, r4\n"
"    movhi r3, r4\n"
"    vdup.8 d24, r3\n"
"    mov   r4, #11\n"
"    vdup.16 q8, r4\n"
"    mov   r4, #45\n"
"    vdup.16 q9, r4\n"
"    mov   r4, #4\n"
"    vdup.16 q10, r4\n"
"    mov   r4, #22\n"
"    vdup.16 q11, r4\n"
"    sub   r4, r2, r1\n"
"    mov   r5, #0\n"
"    mov   r7, #5120\n"
"    mul   r6, r7, r1\n"
"    add   r6, r6, r0\n"
"    movw  r7, #1936\n"
"    add   r6, r6, r7\n"
".Lq17_pop_row:\n"
"    veor  q13, q13, q13\n"
"    mov   r12, #39\n"
".Lq17_pop_chunk:\n"
"    vld4.8 {d0-d3}, [r6]!\n"
"    vmax.u8 d4, d0, d1\n"
"    vmax.u8 d4, d4, d2\n"
"    vcge.u8 d5, d4, d24\n"
"    vmovl.u8 q3, d0\n"
"    vmovl.u8 q4, d1\n"
"    vmovl.u8 q5, d2\n"
"    vsub.s16 q6, q3, q5\n"
"    vsub.s16 q7, q4, q5\n"
"    vcge.s16 q14, q6, q8\n"
"    vcge.s16 q15, q9, q6\n"
"    vand  q14, q14, q15\n"
"    vcge.s16 q15, q7, q10\n"
"    vand  q14, q14, q15\n"
"    vcge.s16 q15, q11, q7\n"
"    vand  q14, q14, q15\n"
"    vmovl.u8 q15, d5\n"
"    vand  q14, q14, q15\n"
"    vceq.i16 q15, q14, #0\n"
"    vmvn  q15, q15\n"
"    vsub.u16 q13, q13, q15\n"
"    subs  r12, r12, #1\n"
"    bne   .Lq17_pop_chunk\n"
"    vpadd.u16 d28, d26, d27\n"
"    vpadd.u16 d28, d28, d28\n"
"    vpadd.u16 d28, d28, d28\n"
"    vmov.u16  r7, d28[0]\n"
"    add   r5, r5, r7\n"
"    cmp   r5, #100\n"
"    bhs   .Lq17_pop_ret1\n"
"    movw  r7, #3872\n"
"    add   r6, r6, r7\n"
"    subs  r4, r4, #1\n"
"    bne   .Lq17_pop_row\n"
"    mov   r0, #0\n"
"    b     .Lq17_pop_done\n"
".Lq17_pop_ret1:\n"
"    mov   r0, #1\n"
".Lq17_pop_done:\n"
"    vpop  {d8-d15}\n"
"    pop   {r4-r8, lr}\n"
"    bx    lr\n"
".ltorg\n"
);
#include "q100_templates.inc"

/* v24: page classification for night theme.
 * v22 probed all four tire digit boxes; those overlapped the motor page "电池电流" label and
 * the power page active power arc, so pages were misclassified as tire.  v23 reduced the tire
 * probe to TirePressure_LFdata (100,191,39,24), which is blank on power/motor pages.
 * v23's motor probe Voltage_text (82,262,90,40) overlapped the dynamic Power_data widget
 * (30,232,204,100): when the power digits grew wider (2+ digits / minus sign) they reached
 * into x82..172 and the power page was intermittently classified as motor, dropping the
 * power-page day template (the "输出功率" background bar flickered on/off).  Probe instead
 * the static "电机转速" label (MotorSpeed_text) at y231..250, which is above the power
 * digits (glyph top y256) and blank on power/tire pages. */
#define Q100_PAGE_BRIGHT_PX 16U
static uint32_t night_box_bright(const uint32_t *fb, uint32_t x0, uint32_t y0,
                                 uint32_t w, uint32_t h, uint32_t th) {
    uint32_t bright = 0U;
    for (uint32_t y = y0; y < y0 + h; y++) {
        const uint32_t *row = fb + y * FB_STRIDE_PIX;
        for (uint32_t x = x0; x < x0 + w; x++) {
            uint32_t px = row[x];
            uint32_t r = (px >> 16) & 0xFFU;
            uint32_t g = (px >> 8) & 0xFFU;
            uint32_t bl = px & 0xFFU;
            uint32_t mx = r;
            if (g > mx) { mx = g; }
            if (bl > mx) { mx = bl; }
            if (mx >= th) {
                bright++;
                if (bright >= Q100_PAGE_BRIGHT_PX) {
                    return 1U;
                }
            }
        }
    }
    return 0U;
}
static uint32_t night_is_tire_page(const uint32_t *fb, uint32_t th) {
    return night_box_bright(fb, 100U, 191U, 39U, 24U, th); /* TirePressure_LFdata */
}
static uint32_t night_is_motor_page(const uint32_t *fb, uint32_t th) {
    return night_box_bright(fb, 85U, 231U, 84U, 20U, th); /* MotorSpeed_text label "电机转速" */
}
static void m2_day_template_row(uint32_t *row, uint32_t y) {
    uint32_t i0 = g_day_row_off[y];
    uint32_t i1 = g_day_row_off[y + 1U];
    for (uint32_t k = i0; k < i1; k++) {
        uint32_t x0 = g_day_runs[k * 2U];
        uint32_t x1 = g_day_runs[k * 2U + 1U];
        for (uint32_t x = x0; x < x1; x++) {
            row[x] |= 0xFF000000U;
        }
    }
}
static void m2_tire_car_restore_row(uint32_t *row, uint32_t y) {
    if (y < Q100_TIRE_CAR_Y0 || y >= Q100_TIRE_CAR_Y0 + Q100_TIRE_CAR_H) {
        return;
    }
    const uint8_t *m = g_tire_car_mask + (y - Q100_TIRE_CAR_Y0) * Q100_TIRE_CAR_STRIDE;
    uint32_t *p = row + Q100_TIRE_CAR_X0;
    for (uint32_t x = 0U; x < Q100_TIRE_CAR_W; x++) {
        if ((m[x >> 3] & (uint8_t)(0x80U >> (x & 7U))) != 0U) {
            p[x] |= 0xFF000000U;
        }
    }
}
/* v23: restore the OEM battery plate silhouette from the day-template mask instead of the old
 * forced full-rectangle opaque block (M2_BATT_*).  Works on every night page. */
static void m2_battery_restore_row(uint32_t *row, uint32_t y) {
    if (y < Q100_BATT_Y0 || y >= Q100_BATT_Y0 + Q100_BATT_H) {
        return;
    }
    const uint8_t *m = g_batt_mask + (y - Q100_BATT_Y0) * Q100_BATT_STRIDE;
    uint32_t *p = row + Q100_BATT_X0;
    for (uint32_t x = 0U; x < Q100_BATT_W; x++) {
        if ((m[x >> 3] & (uint8_t)(0x80U >> (x & 7U))) != 0U) {
            p[x] |= 0xFF000000U;
        }
    }
}
/* v24: OEM seatbelt icon silhouettes + red-presence check.
 * The icons are pure red (255,0,0) when shown; when hidden the area may contain the blue/red
 * Bg_MaskAlarm top strip.  Detect each icon by finding >=32 pure-red pixels (R>=220, G<=60,
 * B<=60) inside its own silhouette; the alpha-blended alarm mask always leaves G/B well above
 * 60, so it cannot false-trigger.  Only when present, clear alpha on that icon's silhouette,
 * so no rectangular hole is punched in the alarm mask. */
#define Q100_SEAT_RED_MIN_R 220U
#define Q100_SEAT_RED_MAX_GB 60U
#define Q100_SEAT_PRESENT_MIN 32U
static uint32_t m2_seatbelt_present(const uint32_t *fb, const uint8_t *mask,
                                    uint32_t x0, uint32_t y0) {
    uint32_t count = 0U;
    for (uint32_t y = 0U; y < 40U; y++) {
        const uint32_t *row = fb + (y0 + y) * FB_STRIDE_PIX + x0;
        const uint8_t *m = mask + y * 5U;
        for (uint32_t x = 0U; x < 40U; x++) {
            if ((m[x >> 3] & (uint8_t)(0x80U >> (x & 7U))) == 0U) {
                continue;
            }
            uint32_t px = row[x];
            uint32_t r = (px >> 16) & 0xFFU;
            uint32_t g = (px >> 8) & 0xFFU;
            uint32_t b = px & 0xFFU;
            if (r >= Q100_SEAT_RED_MIN_R && g <= Q100_SEAT_RED_MAX_GB &&
                b <= Q100_SEAT_RED_MAX_GB) {
                count++;
                if (count >= Q100_SEAT_PRESENT_MIN) {
                    return 1U;
                }
            }
        }
    }
    return 0U;
}
static void m2_seatbelt_clear_mask(uint32_t *row, uint32_t y, const uint8_t *mask,
                                   uint32_t x0, uint32_t y0, uint32_t w) {
    if (y < y0 || y >= y0 + 40U) {
        return;
    }
    const uint8_t *m = mask + (y - y0) * 5U;
    uint32_t *p = row + x0;
    for (uint32_t x = 0U; x < w; x++) {
        if ((m[x >> 3] & (uint8_t)(0x80U >> (x & 7U))) != 0U) {
            p[x] &= 0x00FFFFFFU;
        }
    }
}
static void m2_seatbelt_clear_row(uint32_t *row, uint32_t y, uint32_t flags) {
    if ((flags & 1U) != 0U) {
        m2_seatbelt_clear_mask(row, y, g_seat1_mask, Q100_SEAT1_X0, Q100_SEAT1_Y0, Q100_SEAT1_W);
    }
    if ((flags & 2U) != 0U) {
        m2_seatbelt_clear_mask(row, y, g_seat2_mask, Q100_SEAT2_X0, Q100_SEAT2_Y0, Q100_SEAT2_W);
    }
}

static void apply_cutout_to_fb(uint32_t *fb) {
    uint32_t mode = G_CUTOUT->mode;
    if (mode == 0U || fb == (uint32_t *)0) {
        return;
    }
    if (mode == 1U) {
        uint32_t rx = G_CUTOUT->x;
        uint32_t ry = G_CUTOUT->y;
        uint32_t rw = G_CUTOUT->w;
        uint32_t rh = G_CUTOUT->h;
        if (rx + rw > FB_STRIDE_PIX || ry + rh > FB_HEIGHT_PIX || rw == 0U || rh == 0U) {
            return;
        }
        for (uint32_t row = ry; row < ry + rh; row++) {
            uint32_t *p = fb + row * FB_STRIDE_PIX + rx;
            for (uint32_t col = 0; col < rw; col++) {
                p[col] &= 0x00FFFFFFU; /* Clear Alpha only; preserve OEM RGB for instant restore */
            }
        }
        uint32_t s = (uint32_t)(fb + ry * FB_STRIDE_PIX);
        uint32_t e = (uint32_t)(fb + (ry + rh) * FB_STRIDE_PIX);
        FN_DCACHE_CLEAN(s, e);
    } else if (mode == 2U) {
        uint32_t th = G_CUTOUT->thresh;
        /* v24: check seatbelt icons on the raw OEM frame before any alpha/keying changes. */
        uint32_t seat_flags = 0U;
        if (m2_seatbelt_present(fb, g_seat1_mask, Q100_SEAT1_X0, Q100_SEAT1_Y0) != 0U) { seat_flags |= 1U; }
        if (m2_seatbelt_present(fb, g_seat2_mask, Q100_SEAT2_X0, Q100_SEAT2_Y0) != 0U) { seat_flags |= 2U; }
        /* v11: DAY (white) theme branch.
         * The day theme OEM AWTK layer is the inverse of the night one: a light-blue page
         * (bg ~ (162..228, 208..241, 251..255)) with dark text / grey dial arcs / coloured icons.
         * The night rules (keep bright, drop dark) therefore kept the whole pale page opaque and
         * the SR background only showed inside the wiped ADAS rect ("白色主题显示异常").
         * Theme probe: page-bg pixel (30,40) is (51,50,81) at night, (186,229,254) in day.
         * Day rules: clear the light-blue page bg (b >= 240 && b >= r+15) -> SR shows full screen;
         * keep everything else (dark text, dials, icons, battery, PRND); wipe the whole ADAS rect
         * like night (day-theme OEM popup pills are not preserved in v11). */
        {
            /* v20: sample the 4 corner background pixels (all four are plain page bg on every
             * night/day page; day mx>=250, night mx<=85).  Majority vote avoids a single stale /
             * icon pixel mis-selecting the day branch on a night page (which left the whole
             * purple night page opaque and only exposed the SR scene through the ADAS rect). */
            static const uint32_t probe_off[4] = {
                20U * FB_STRIDE_PIX + 30U,
                20U * FB_STRIDE_PIX + 1250U,
                460U * FB_STRIDE_PIX + 30U,
                460U * FB_STRIDE_PIX + 1250U
            };
            uint32_t bright = 0U;
            for (uint32_t pi = 0U; pi < 4U; pi++) {
                uint32_t pp = fb[probe_off[pi]];
                uint32_t pb = pp & 0xFFU;
                uint32_t pg = (pp >> 8) & 0xFFU;
                uint32_t pr = (pp >> 16) & 0xFFU;
                uint32_t pmx = pr;
                if (pg > pmx) { pmx = pg; }
                if (pb > pmx) { pmx = pb; }
                if (pmx >= 150U) { bright++; }
            }
            if (bright >= 2U) {
                /* v17: whole-frame day rule, NEON */
                for (uint32_t y = 0; y < FB_HEIGHT_PIX; y++) {
                    uint32_t *row = fb + (uint32_t)y * FB_STRIDE_PIX;
                    if (y >= M2_ADAS_Y0 && y < M2_ADAS_Y1) {
                        m2_day_row(row, 0U, M2_ADAS_X0);
                        m2_clear_alpha_row(row, M2_ADAS_X0, M2_ADAS_X1);
                        m2_day_row(row, M2_ADAS_X1, FB_STRIDE_PIX);
                    } else {
                        m2_day_row(row, 0U, FB_STRIDE_PIX);
                    }
                    m2_seatbelt_clear_row(row, y, seat_flags);
                }
                FN_DCACHE_CLEAN((uint32_t)fb, (uint32_t)fb + FB_BYTES);
                return;
            }
        }
        /* v23: classify night page: 0=power (day template), 1=tire (OEM car mask), 2=motor (key only). */
        uint32_t page_kind = 0U;
        if (night_is_tire_page(fb, 110U) != 0U) {
            page_kind = 1U;
        } else if (night_is_motor_page(fb, 110U) != 0U) {
            page_kind = 2U;
        }
        /* v7: per-band popup bubble presence (bit0=band A, bit1=band B, bit2=band C) */
        uint32_t pop_bub = 0U;
        if (pop_band_has_text(fb, M2_POP_Y0A, M2_POP_Y1A, th) != 0U) { pop_bub |= 1U; }
        if (pop_band_has_text(fb, M2_POP_Y0B, M2_POP_Y1B, th) != 0U) { pop_bub |= 2U; }
        if (pop_band_has_text(fb, M2_POP_Y0C, M2_POP_Y1C, th) != 0U) { pop_bub |= 4U; }
        for (uint32_t y = 0; y < FB_HEIGHT_PIX; y++) {
            uint32_t *row = fb + (uint32_t)y * FB_STRIDE_PIX;
            if (y < M2_ADAS_Y0) {
                /* Night bright-key keeps dynamic text/icons; PRND keeps dim letters down to mx>=70.
                 * Then the day template (power) or tire car mask (tire) restores static dark UI.
                 * Motor page has no static dark background UI to restore. */
                m2_night_row(row, M2_WIN_X0, M2_WIN_X1, th);
                if (y >= M2_PRND_Y0 && y < M2_PRND_Y1) {
                    m2_night_prnd_restore_row(row, M2_PRND_X0, M2_PRND_X1);
                }
                if (page_kind == 1U) {
                    m2_tire_car_restore_row(row, y);
                } else if (page_kind == 0U) {
                    m2_day_template_row(row, y);
                }
                m2_seatbelt_clear_row(row, y, seat_flags);
                continue;
            }
            /* y >= M2_ADAS_Y0 (114..479): night key on left/right, ADAS zone wipe, popup bubble. */
            m2_night_row(row, M2_WIN_X0, M2_ADAS_X0, th);
            uint32_t pop_y0 = 0U;
            uint32_t pop_y1 = 0U;
            uint32_t pop_on = 0U;
            if (y >= M2_POP_Y0A && y < M2_POP_Y1A) {
                pop_y0 = M2_POP_Y0A; pop_y1 = M2_POP_Y1A;
                if ((pop_bub & 1U) != 0U) { pop_on = 1U; }
            } else if (y >= M2_POP_Y0B && y < M2_POP_Y1B) {
                pop_y0 = M2_POP_Y0B; pop_y1 = M2_POP_Y1B;
                if ((pop_bub & 2U) != 0U) { pop_on = 1U; }
            } else if (y >= M2_POP_Y0C && y < M2_POP_Y1C) {
                pop_y0 = M2_POP_Y0C; pop_y1 = M2_POP_Y1C;
                if ((pop_bub & 4U) != 0U) { pop_on = 1U; }
            }
            if (pop_on == 0U) {
                /* no popup in this band: v4/v5/v7 wipe the OEM ADAS scene (lanes/targets/radar,
                 * plus the OEM car-model box v9) so the SR self car shows through */
                m2_clear_alpha_row(row, M2_ADAS_X0, M2_ADAS_X1);
            } else {
                /* v8: bubble present in this band -> solid rounded-rect background + OEM text;
                 * columns outside the bubble rect are wiped like the plain ADAS scene */
                m2_clear_alpha_row(row, M2_ADAS_X0, M2_POP_X0);
                m2_clear_alpha_row(row, M2_POP_X1, M2_ADAS_X1);
                uint32_t dy = 0U;
                if (y < pop_y0 + M2_POP_RADIUS) {
                    dy = pop_y0 + M2_POP_RADIUS - y;
                } else if (y >= pop_y1 - M2_POP_RADIUS) {
                    dy = y - (pop_y1 - 1U - M2_POP_RADIUS);
                }
                for (uint32_t x = M2_POP_X0; x < M2_POP_X1; x++) {
                    uint32_t px = row[x];
                    uint32_t b = px & 0xFFU;
                    uint32_t g = (px >> 8) & 0xFFU;
                    uint32_t r = (px >> 16) & 0xFFU;
                    uint32_t mx = r;
                    int32_t br, gr;
                    if (g > mx) { mx = g; }
                    if (b > mx) { mx = b; }
                    br = (int32_t)b - (int32_t)r;
                    gr = (int32_t)g - (int32_t)r;
                    if (mx >= th && br >= M2_POP_BR_MIN && br <= M2_POP_BR_MAX &&
                        gr >= M2_POP_GR_MIN && gr <= M2_POP_GR_MAX) {
                        continue; /* v5/v8: keep OEM popup text pixels */
                    }
                    uint32_t inside = 1U;
                    if (dy != 0U) {
                        uint32_t dx = 0U;
                        if (x < M2_POP_X0 + M2_POP_RADIUS) {
                            dx = M2_POP_X0 + M2_POP_RADIUS - x;
                        } else if (x >= M2_POP_X1 - M2_POP_RADIUS) {
                            dx = x - (M2_POP_X1 - M2_POP_RADIUS - 1U);
                        }
                        if (dx != 0U && (dx * dx + dy * dy) > (M2_POP_RADIUS * M2_POP_RADIUS)) {
                            inside = 0U;
                        }
                    }
                    if (inside != 0U) {
                        row[x] = ((uint32_t)M2_POP_SOLID_R << 16) |
                                 ((uint32_t)M2_POP_SOLID_G << 8) |
                                 (uint32_t)M2_POP_SOLID_B | 0xFF000000U;
                    } else {
                        row[x] &= 0x00FFFFFFU;
                    }
                }
            }
            m2_night_row(row, M2_ADAS_X1, M2_WIN_X1, th);
            if (page_kind == 1U) {
                m2_tire_car_restore_row(row, y);
            } else if (page_kind == 0U) {
                m2_day_template_row(row, y);
            }
            /* v23: OEM battery plate silhouette (day template) replaces the old full-rect block. */
            m2_battery_restore_row(row, y);
            m2_seatbelt_clear_row(row, y, seat_flags);
        }
        FN_DCACHE_CLEAN((uint32_t)fb, (uint32_t)fb + FB_BYTES);
    }
}

static void apply_cutout_both_fbs(void) {
    uint32_t base = FN_FB_GET_BASE();
    if (base < 0x20000000U || base >= 0x24000000U) {
        return;
    }
    /* OEM AWTK pool (q100 0x20063230) allocates 3 framebuffers: fb0, fb1, fb2 (0x258000 each) */
    for (uint32_t b = 0; b < 3U; b++) {
        apply_cutout_to_fb((uint32_t *)(base + b * FB_BYTES));
    }
}

static void restore_alpha_both_fbs(uint32_t prev_mode, uint32_t rx, uint32_t ry,
                                   uint32_t rw, uint32_t rh) {
    uint32_t base = FN_FB_GET_BASE();
    if (base < 0x20000000U || base >= 0x24000000U) {
        return;
    }
    for (uint32_t b = 0; b < 3U; b++) {
        uint32_t *fb = (uint32_t *)(base + b * FB_BYTES);
        if (prev_mode == 1U && rx + rw <= FB_STRIDE_PIX && ry + rh <= FB_HEIGHT_PIX && rw > 0U && rh > 0U) {
            for (uint32_t row = ry; row < ry + rh; row++) {
                uint32_t *p = fb + row * FB_STRIDE_PIX + rx;
                for (uint32_t col = 0; col < rw; col++) {
                    p[col] |= 0xFF000000U;
                }
            }
            FN_DCACHE_CLEAN((uint32_t)(fb + ry * FB_STRIDE_PIX),
                            (uint32_t)(fb + (ry + rh) * FB_STRIDE_PIX));
        } else if (prev_mode == 2U) {
            uint32_t total = FB_STRIDE_PIX * FB_HEIGHT_PIX;
            for (uint32_t i = 0; i < total; i++) {
                fb[i] |= 0xFF000000U;
            }
            FN_DCACHE_CLEAN((uint32_t)fb, (uint32_t)fb + FB_BYTES);
        }
    }
}

static void stop_video_session(vid_state_t *st) {
    uint32_t prev_cut = G_CUTOUT->mode;
    uint32_t prev_x = G_CUTOUT->x;
    uint32_t prev_y = G_CUTOUT->y;
    uint32_t prev_w = G_CUTOUT->w;
    uint32_t prev_h = G_CUTOUT->h;
    G_CUTOUT->mode = 0U;

    if (prev_cut != 0U) {
        /* Keep layer 0 visible while we arm restore_cnt & drain any in-flight AWTK frame */
        G_CUTOUT->restore_cnt = 4U;
        restore_alpha_both_fbs(prev_cut, prev_x, prev_y, prev_w, prev_h);
        FN_VTASK_DELAY(40U);
        /* Second pass guarantees any AWTK frame that was mid-cutout at STOP is 100% opaque */
        restore_alpha_both_fbs(2U, 0U, 0U, FB_STRIDE_PIX, FB_HEIGHT_PIX);
        FN_LCD_WAIT_VSYNC();
    }

    if (st->display_on || st->blend_saved) {
        /* Restore original LCD blending, coefficients, and AWTK cluster layer 1 */
        if (st->blend_saved) {
            REG_LCD_BLENDING_CFG = st->saved_blend_reg;
            st->blend_saved = 0U;
        }
        FN_LCD_COEFF_ENABLE(0, 0);
        FN_LCD_SET_MULT_COEF(0, 64U);
        FN_LCD_COEFF_ENABLE(1, 0);
        FN_LCD_SET_MULT_COEF(1, 64U);
        FN_LCD_ENABLE(0, 0);
        FN_LCD_ENABLE(1, 1);
        FN_LCD_SET_SYNC(1);
        FN_LCD_SET_SYNC(0);
        st->display_on = 0U;
    }
    if (st->last_disp_buf != 0U) {
        if (FN_VBUF_LOCK(10U) == 1) {
            FN_VBUF_RELEASE(st->last_disp_buf);
            FN_VBUF_UNLOCK();
        }
        st->last_disp_buf = 0U;
    }
    if (st->mfc_handle != (void *)0) {
        FN_MFC_UNINIT(st->mfc_handle);
        st->mfc_handle = (void *)0;
    }
    if (st->jpg_raw != (void *)0) {
        FN_VPORT_FREE(st->jpg_raw);
        st->jpg_raw = (void *)0;
        st->jpg_buf = (uint8_t *)0;
    }
    st->disp_w = 0U;
    st->disp_h = 0U;
    st->win_x = 0U;
    st->win_y = 0U;
    st->keep_layer1 = 0U;
    st->l1_alpha = 0U;
    st->l0_alpha = 0U;
    st->set_blend = 0U;
    st->session_active = 0U;
    G_CUTOUT->video_state = 0U;
}

static uint8_t start_video_session(vid_state_t *st, const xg10_start_cfg_t *cfg) {
    if (G_CUTOUT->allow_disp == 0U) {
        return ERR_DISALLOWED;
    }
    if (cfg != (const xg10_start_cfg_t *)0) {
        uint8_t l0_max = (cfg->keep_layer1 == 2U) ? 255U : 64U;
        if (cfg->x >= 1280U || cfg->y >= 480U || cfg->l1_alpha > 64U || cfg->l0_alpha > l0_max) {
            return ERR_BAD_FRAME;
        }
        st->win_x = cfg->x;
        st->win_y = cfg->y;
        st->keep_layer1 = cfg->keep_layer1; /* 0=exclusive, 1=rect cutout, 2=luma-key, 3=raw */
        st->l1_alpha = cfg->l1_alpha;
        st->l0_alpha = cfg->l0_alpha;
        st->set_blend = ((cfg->flags & START_FLAG_SET_BLEND) != 0U) ? 1U : 0U;
        st->req_blend_reg = cfg->blend_reg;
    } else {
        st->win_x = 0U;
        st->win_y = 0U;
        st->keep_layer1 = 0U;
        st->l1_alpha = 0U;
        st->l0_alpha = 0U;
        st->set_blend = 0U;
        st->req_blend_reg = 0U;
    }
    /* Force layer re-apply on next decoded frame */
    st->disp_w = 0U;
    st->disp_h = 0U;

    if (st->jpg_raw == (void *)0) {
        void *raw = FN_PVPORT_MALLOC(MAX_JPEG_SIZE + JPEG_ALIGN);
        if (raw == (void *)0) {
            return ERR_OOM;
        }
        st->jpg_raw = raw;
        uint32_t aligned = ((uint32_t)raw + (JPEG_ALIGN - 1U)) & ~(JPEG_ALIGN - 1U);
        st->jpg_buf = (uint8_t *)aligned;
    }
    if (st->mfc_handle == (void *)0) {
        void *h = FN_MFC_INIT(MFC_FMT_JPEG);
        if (h == (void *)0) {
            FN_VPORT_FREE(st->jpg_raw);
            st->jpg_raw = (void *)0;
            st->jpg_buf = (uint8_t *)0;
            return ERR_MFC_INIT;
        }
        st->mfc_handle = h;
    }
    st->session_active = 1U;
    st->last_activity_tick = FN_XTASK_GET_TICKS();
    return ERR_OK;
}

static uint8_t decode_and_display_mjpeg(vid_state_t *st, uint32_t jpg_len) {
    if (G_CUTOUT->allow_disp == 0U) {
        if (st->session_active) {
            stop_video_session(st);
        }
        return ERR_DISALLOWED;
    }
    if (!st->session_active || st->jpg_buf == (uint8_t *)0 || st->mfc_handle == (void *)0) {
        return ERR_NO_SESSION;
    }
    if (jpg_len < 16U || jpg_len > MAX_JPEG_SIZE) {
        st->err_frames++;
        return ERR_BAD_FRAME;
    }
    /* Minimal JPEG SOI check */
    if (st->jpg_buf[0] != 0xFFU || st->jpg_buf[1] != 0xD8U) {
        st->err_frames++;
        return ERR_BAD_FRAME;
    }
    if (FN_VBUF_LOCK(10U) != 1) {
        st->err_frames++;
        return ERR_VBUF_BUSY;
    }

    /* Guard against configASSERT inside video_buf_get_free when both slots are busy */
    if (REG_VBUF0_STATE != 0U && REG_VBUF1_STATE != 0U) {
        FN_VBUF_UNLOCK();
        st->err_frames++;
        return ERR_VBUF_BUSY;
    }

    uint32_t out_buf = FN_VBUF_GET_FREE();
    if (out_buf == 0U) {
        FN_VBUF_UNLOCK();
        st->err_frames++;
        return ERR_VBUF_BUSY;
    }

    /* Clean D-cache for JPEG bitstream so Hantro G1 DMA reads fresh DDR bytes */
    uint32_t jpg_start = (uint32_t)st->jpg_buf;
    FN_DCACHE_CLEAN(jpg_start, jpg_start + jpg_len);

    mfc_jpeg_hdr_t hdr;
    zero_bytes((uint8_t *)&hdr, (uint32_t)sizeof(hdr));
    hdr.mfc_handle = st->mfc_handle;
    hdr.jpg_addr   = jpg_start;
    hdr.jpg_size   = jpg_len;
    hdr.y_addr     = out_buf;

    uint32_t t_mfc0 = FN_XTASK_GET_TICKS();
    int32_t rc = FN_MFC_JPEGDEC(&hdr);
    st->acc_mfc_ms += FN_XTASK_GET_TICKS() - t_mfc0; /* v15 */
    if (rc != 0 || hdr.y_addr == 0U || hdr.uv_addr == 0U ||
        hdr.out_fmt != MFC_OUT_YUV420SP ||
        hdr.coded_w == 0U || hdr.coded_h == 0U ||
        ((uint32_t)st->win_x + (uint32_t)hdr.coded_w) > 1280U ||
        ((uint32_t)st->win_y + (uint32_t)hdr.coded_h) > 480U) {
        FN_VBUF_RELEASE(out_buf);
        FN_VBUF_UNLOCK();
        st->err_frames++;
        return ERR_DECODE_FAIL;
    }

    /* Configure LCD layer 0 (and optional PiP/blending) on first valid frame or config change */
    uint32_t w = (uint32_t)hdr.coded_w;
    uint32_t h = (uint32_t)hdr.coded_h;
    if (!st->display_on || st->disp_w != w || st->disp_h != h) {
        if (st->set_blend) {
            if (!st->blend_saved) {
                st->saved_blend_reg = REG_LCD_BLENDING_CFG;
                st->blend_saved = 1U;
            }
            REG_LCD_BLENDING_CFG = st->req_blend_reg;
        }
        FN_LCD_SET_POS(0, (int32_t)st->win_x, (int32_t)st->win_y);
        FN_LCD_SET_SIZE(0, w, h);
        FN_LCD_SET_FMT(0, 0);         /* 0 = YUV420 */
        FN_LCD_SET_YUV420_MODE(0, 1); /* 1 = Semi-Planar NV12 */
        if (st->keep_layer1 != 2U && st->l0_alpha > 0U) {
            FN_LCD_COEFF_ENABLE(0, 1);
            FN_LCD_SET_MULT_COEF(0, st->l0_alpha);
        } else {
            FN_LCD_COEFF_ENABLE(0, 0);
            FN_LCD_SET_MULT_COEF(0, 64U);
        }
        if (st->l1_alpha > 0U) {
            FN_LCD_COEFF_ENABLE(1, 1);
            FN_LCD_SET_MULT_COEF(1, st->l1_alpha);
        } else {
            FN_LCD_COEFF_ENABLE(1, 0);
            FN_LCD_SET_MULT_COEF(1, 64U);
        }
        if (st->keep_layer1 == 1U || st->keep_layer1 == 2U) {
            G_CUTOUT->restore_cnt = 0U;
            G_CUTOUT->x = st->win_x;
            G_CUTOUT->y = st->win_y;
            G_CUTOUT->w = w;
            G_CUTOUT->h = h;
            G_CUTOUT->thresh = (st->l0_alpha > 0U) ? (uint32_t)st->l0_alpha : 24U;
            G_CUTOUT->mode = st->keep_layer1;
            /* Immediately punch alpha hole on both AWTK FBs (even if dashboard is static) */
            apply_cutout_both_fbs();
        } else {
            G_CUTOUT->mode = 0U;
        }
        FN_LCD_ENABLE(0, 1);
        FN_LCD_ENABLE(1, (st->keep_layer1 != 0U) ? 1U : 0U);
        st->display_on = 1U;
        st->disp_w = w;
        st->disp_h = h;
        G_CUTOUT->video_state = (st->keep_layer1 == 0U) ? 2U : ((st->keep_layer1 == 1U) ? 3U : 4U);
    }

    /* Flip frame: same LCD sequence as the OEM video/bootanim path */
    FN_LCD_SET_YADDR(0, hdr.y_addr);
    FN_LCD_SET_UADDR(0, hdr.uv_addr);
    FN_LCD_SET_VADDR(0, hdr.v_addr);
    FN_LCD_SET_SYNC(0);
    FN_LCD_SET_SYNC(1);
    uint32_t t_vs0 = FN_XTASK_GET_TICKS();
    FN_LCD_WAIT_VSYNC();
    st->acc_vsync_ms += FN_XTASK_GET_TICKS() - t_vs0; /* v15 */
    FN_VBUF_SET_DISPLAY(out_buf);
    st->last_disp_buf = out_buf;

    FN_VBUF_UNLOCK();

    st->decoded_frames++;
    st->last_activity_tick = FN_XTASK_GET_TICKS();
    return ERR_OK;
}

/* Periodic maintenance: splash trigger, gesture cutoff, 3s watchdog & telemetry. */
static int32_t service_timers(int32_t sock, vid_state_t *st) {
    uint32_t now = FN_XTASK_GET_TICKS();
    uint32_t cur_allow = G_CUTOUT->allow_disp;
    uint32_t cur_page = G_CUTOUT->cur_page;
    if (st->session_active && (cur_allow == 0U || (uint32_t)(now - st->last_activity_tick) >= WATCHDOG_TICKS)) {
        stop_video_session(st);
    }
    if ((uint32_t)(now - st->last_telem_tick) >= TELEM_PERIOD_TICKS ||
        cur_allow != st->last_rep_allow || cur_page != st->last_rep_page) {
        st->last_rep_allow = cur_allow;
        st->last_rep_page = cur_page;
        int32_t sr = send_telemetry(sock, st);
        if (sr <= 0) {
            return sr;
        }
        st->last_telem_tick = now;
        st->acc_idle_ms = 0U; st->acc_rx_ms = 0U; st->acc_dec_ms = 0U; st->acc_max_dec_ms = 0U; /* v14: reset timing window */
        st->acc_mfc_ms = 0U; st->acc_vsync_ms = 0U; /* v15 */
        G_CUTOUT->cut_ms_acc = 0U; G_CUTOUT->cut_push_acc = 0U; G_CUTOUT->cut_max_ms = 0U; /* v15 */
    }
    return 1;
}

static void check_capture_session_guard(vid_state_t *st, uint32_t now) {
    if (st->session_active &&
        (G_CUTOUT->allow_disp == 0U || (uint32_t)(now - st->last_activity_tick) >= WATCHDOG_TICKS)) {
        stop_video_session(st);
    }
}

/* Bounded TCP send with capture deadline and live gesture/watchdog enforcement.
 * Returns 1 on full transfer, -1 on error/timeout (caller must drop connection).
 */
static int32_t send_all_bounded(int32_t sock, const uint8_t *buf, uint32_t len,
                                uint32_t cap_start, vid_state_t *st) {
    uint32_t sent = 0U;
    while (sent < len) {
        uint32_t now = FN_XTASK_GET_TICKS();
        check_capture_session_guard(st, now);
        now = FN_XTASK_GET_TICKS();
        if ((uint32_t)(now - cap_start) >= CAPTURE_TIMEOUT_TICKS) {
            return -1;
        }
        int32_t r = FN_FR_SEND(sock, buf + sent, len - sent, 0);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            now = FN_XTASK_GET_TICKS();
            check_capture_session_guard(st, now);
            now = FN_XTASK_GET_TICKS();
            if ((uint32_t)(now - cap_start) >= CAPTURE_TIMEOUT_TICKS) {
                return -1;
            }
            continue;
        }
        sent += (uint32_t)r;
    }
    return 1;
}

/* Best-effort L1 framebuffer capture (120 x 4-row chunks, zero heap allocation).
 * Never refreshes st->last_activity_tick so capture cannot extend the 3s video watchdog.
 */
static int32_t handle_capture_req(int32_t sock, uint32_t req_seq,
                                  uint32_t payload_len, vid_state_t *st) {
    if (payload_len != 0U) {
        return send_ack(sock, req_seq, MSG_CAPTURE_REQ, ERR_BAD_FRAME);
    }

    /* Read sequence before last_fb (paired with barrier in hook_fb_push_ready) to never miss refreshes. */
    uint32_t seq_before = G_CUTOUT->fb_push_seq;
    __asm__ volatile("" ::: "memory");
    uint32_t fb = G_CUTOUT->last_fb;
    uint32_t base = FN_FB_GET_BASE();
    if (!is_valid_fb_pool(base, fb)) {
        return send_ack(sock, req_seq, MSG_CAPTURE_REQ, ERR_BUSY);
    }

    struct __attribute__((packed)) {
        xg10_hdr_t           hdr;
        xg10_capture_chunk_t meta;
    } pkt;

    const uint32_t chunk_bytes = CAPTURE_CHUNK_ROWS * FB_STRIDE_PIX * 4U; /* 20,480 B */
    const uint32_t cap_start = FN_XTASK_GET_TICKS();
    const uint8_t *fb_bytes = (const uint8_t *)fb;

    pkt.hdr.magic       = XG10_MAGIC;
    pkt.hdr.version     = XG10_VERSION;
    pkt.hdr.msg_type    = MSG_CAPTURE_DATA;
    pkt.hdr.flags       = 0U;
    pkt.hdr.seq         = req_seq;
    pkt.hdr.payload_len = (uint32_t)sizeof(xg10_capture_chunk_t) + chunk_bytes;
    pkt.hdr.crc32       = 0U;

    for (uint32_t idx = 0U; idx < CAPTURE_TOTAL_CHUNKS; idx++) {
        check_capture_session_guard(st, FN_XTASK_GET_TICKS());

        pkt.meta.chunk_idx  = (uint16_t)idx;
        pkt.meta.chunk_y    = (uint16_t)(idx * CAPTURE_CHUNK_ROWS);
        pkt.meta.chunk_rows = (uint16_t)CAPTURE_CHUNK_ROWS;
        pkt.meta.flags      = (G_CUTOUT->fb_push_seq != seq_before) ? CAPTURE_FLAG_REFRESHED : 0U;

        if (send_all_bounded(sock, (const uint8_t *)&pkt, (uint32_t)sizeof(pkt), cap_start, st) <= 0) {
            return -1;
        }
        if (send_all_bounded(sock, fb_bytes + idx * chunk_bytes, chunk_bytes, cap_start, st) <= 0) {
            return -1;
        }
        if (((idx + 1U) & 3U) == 0U && (idx + 1U) < CAPTURE_TOTAL_CHUNKS) {
            FN_VTASK_DELAY(1U);
        }
    }

    xg10_ack_pkt_t ack;
    fill_ack_pkt(&ack, req_seq, MSG_CAPTURE_REQ, ERR_OK);
    return send_all_bounded(sock, (const uint8_t *)&ack, (uint32_t)sizeof(ack), cap_start, st);
}

/* Read exact `need` bytes into `dst` (or discard if dst == NULL).
 * Runs watchdog & telemetry cleanly while waiting for data.
 * Only refreshes video activity when touch_activity != 0 (active MJPEG payload).
 * Returns 1 on success, <= 0 on disconnect/error.
 */
static int32_t recv_exact(int32_t sock, void *fdset, vid_state_t *st,
                          uint8_t *dst, uint32_t need, uint8_t touch_activity) {
    uint8_t discard[256];
    uint32_t got = 0U;
    uint8_t guard_jpg = (touch_activity != 0U || (dst != (uint8_t *)0 && dst == st->jpg_buf)) ? 1U : 0U;

    while (got < need) {
        uint32_t t_sel0 = FN_XTASK_GET_TICKS();
        int32_t ev = FN_FR_SELECT(fdset, 100U);
        st->acc_idle_ms += FN_XTASK_GET_TICKS() - t_sel0;
        if (ev < 0) {
            return -1;
        }
        if (ev > 0) {
            uint32_t bits = FN_FR_FD_ISSET(sock, fdset);
            if ((bits & FR_EV_EXCEPT) != 0U) {
                return -1;
            }
            if ((bits & FR_EV_READ) != 0U) {
                uint32_t rem = need - got;
                uint8_t *target;
                uint32_t ask;
                if (dst != (uint8_t *)0) {
                    target = dst + got;
                    ask = (rem > 16384U) ? 16384U : rem;
                } else {
                    target = discard;
                    ask = (rem > sizeof(discard)) ? (uint32_t)sizeof(discard) : rem;
                }
                uint32_t t_rx0 = FN_XTASK_GET_TICKS();
                int32_t r = FN_FR_RECV(sock, target, ask, 0);
                st->acc_rx_ms += FN_XTASK_GET_TICKS() - t_rx0;
                if (r <= 0) {
                    return -1;
                }
                got += (uint32_t)r;
                if (touch_activity && st->session_active) {
                    st->last_activity_tick = FN_XTASK_GET_TICKS();
                }
            }
        }
        if (got == 0U) {
            /* Idle between frames: run watchdog + 2s telemetry */
            if (service_timers(sock, st) <= 0) {
                return -1;
            }
            if (guard_jpg && (!st->session_active || st->jpg_buf != dst)) {
                /* Session stopped (watchdog/allow_disp=0) while waiting for payload: abort to prevent UAF */
                return -1;
            }
        } else {
            /* Mid-frame stall: if watchdog fires, abort recv immediately to avoid UAF on jpg_buf */
            uint32_t now = FN_XTASK_GET_TICKS();
            if (st->session_active && (uint32_t)(now - st->last_activity_tick) >= WATCHDOG_TICKS) {
                stop_video_session(st);
                return -1;
            }
        }
    }
    return 1;
}

static void vid10010_task(void *param) {
    (void)param;
    /* All mutable state lives on the FreeRTOS task stack (0x22xxxxxx RW heap) */
    vid_state_t st;
    zero_bytes((uint8_t *)&st, (uint32_t)sizeof(st));

    for (;;) {
        void *fdset = FN_FR_CREATE_SET();
        int32_t sock = FN_FR_SOCKET(FR_AF_INET, FR_SOCK_STREAM, FR_IPPROTO_TCP);
        if (sock == 0 || sock == -1 || fdset == (void *)0) {
            if (sock != 0 && sock != -1) {
                FN_FR_CLOSE(sock);
            }
            if (fdset != (void *)0) {
                FN_FR_DELETE_SET(fdset);
            }
            FN_VTASK_DELAY(2000U);
            continue;
        }

        FN_NCM_CFG_SOCK(sock);
        if (FN_NCM_CONNECT_HOST(sock, XG10_PORT) != 0) {
            FN_FR_CLOSE(sock);
            FN_FR_DELETE_SET(fdset);
            FN_VTASK_DELAY(2000U);
            continue;
        }

        uint32_t rcv_to = 100U;
        uint32_t snd_to = 100U;
        FN_FR_SETSOCKOPT(sock, 0, FR_SO_RCVTIMEO, &rcv_to, 4U);
        if (FN_FR_SETSOCKOPT(sock, 0, FR_SO_SNDTIMEO, &snd_to, 4U) != 0) {
            FN_FR_CLOSE(sock);
            FN_FR_DELETE_SET(fdset);
            FN_VTASK_DELAY(2000U);
            continue;
        }
        FN_FR_FD_SET(sock, fdset, FR_EV_READ | FR_EV_EXCEPT);

        st.reconnects++;
        st.last_telem_tick = FN_XTASK_GET_TICKS();
        st.last_activity_tick = st.last_telem_tick;
        st.last_rep_allow = G_CUTOUT->allow_disp;
        st.last_rep_page = G_CUTOUT->cur_page;

        if (send_telemetry(sock, &st) > 0) {
            for (;;) {
                xg10_hdr_t hdr;
                if (recv_exact(sock, fdset, &st, (uint8_t *)&hdr, (uint32_t)sizeof(hdr), 0U) <= 0) {
                    break;
                }
                if (hdr.magic != XG10_MAGIC || hdr.version != XG10_VERSION ||
                    hdr.payload_len > MAX_JPEG_SIZE) {
                    /* Framing desync or oversized packet: drop & reconnect cleanly */
                    break;
                }

                if (hdr.msg_type == MSG_VIDEO_MJPEG) {
                    if (st.session_active && st.jpg_buf != (uint8_t *)0 && hdr.payload_len > 0U) {
                        if (recv_exact(sock, fdset, &st, st.jpg_buf, hdr.payload_len, 1U) <= 0) {
                            break;
                        }
                        uint32_t t_dec0 = FN_XTASK_GET_TICKS();
                        uint8_t err = decode_and_display_mjpeg(&st, hdr.payload_len);
                        uint32_t t_dec1 = FN_XTASK_GET_TICKS();
                        st.acc_dec_ms += t_dec1 - t_dec0;
                        if (t_dec1 - t_dec0 > st.acc_max_dec_ms) {
                            st.acc_max_dec_ms = t_dec1 - t_dec0;
                        }
                        if ((hdr.flags & FLAG_WANT_ACK) != 0U || err != ERR_OK) {
                            if (send_ack(sock, hdr.seq, hdr.msg_type, err) <= 0) {
                                break;
                            }
                        }
                    } else {
                        if (hdr.payload_len > 0U &&
                            recv_exact(sock, fdset, &st, (uint8_t *)0, hdr.payload_len, 0U) <= 0) {
                            break;
                        }
                        if ((hdr.flags & FLAG_WANT_ACK) != 0U) {
                            if (send_ack(sock, hdr.seq, hdr.msg_type, ERR_NO_SESSION) <= 0) {
                                break;
                            }
                        }
                    }
                } else if (hdr.msg_type == MSG_CAPTURE_REQ) {
                    if (hdr.payload_len > 0U &&
                        recv_exact(sock, fdset, &st, (uint8_t *)0, hdr.payload_len, 0U) <= 0) {
                        break;
                    }
                    if (handle_capture_req(sock, hdr.seq, hdr.payload_len, &st) <= 0) {
                        break;
                    }
                } else {
                    xg10_start_cfg_t cfg;
                    xg10_set_gate_t sg;
                    uint8_t has_cfg = 0U;
                    uint8_t has_sg = 0U;
                    if (hdr.msg_type == MSG_START_SESSION && hdr.payload_len == (uint32_t)sizeof(cfg)) {
                        if (recv_exact(sock, fdset, &st, (uint8_t *)&cfg, (uint32_t)sizeof(cfg), 0U) <= 0) {
                            break;
                        }
                        has_cfg = 1U;
                    } else if (hdr.msg_type == MSG_SET_GATE && hdr.payload_len == (uint32_t)sizeof(sg)) {
                        if (recv_exact(sock, fdset, &st, (uint8_t *)&sg, (uint32_t)sizeof(sg), 0U) <= 0) {
                            break;
                        }
                        has_sg = 1U;
                    } else if (hdr.payload_len > 0U) {
                        if (recv_exact(sock, fdset, &st, (uint8_t *)0, hdr.payload_len, 0U) <= 0) {
                            break;
                        }
                    }

                    uint8_t err = ERR_UNSUPPORTED;
                    if (hdr.msg_type == MSG_START_SESSION) {
                        err = start_video_session(&st, has_cfg ? &cfg : (const xg10_start_cfg_t *)0);
                    } else if (hdr.msg_type == MSG_STOP_SESSION) {
                        stop_video_session(&st);
                        err = ERR_OK;
                    } else if (hdr.msg_type == MSG_PING) {
                        if (st.session_active) {
                            st.last_activity_tick = FN_XTASK_GET_TICKS();
                        }
                        err = ERR_OK;
                    } else if (hdr.msg_type == MSG_SET_GATE) {
                        if (!has_sg || sg.magic != SET_GATE_MAGIC || sg.enable > 1U || sg.play_splash > 1U) {
                            err = ERR_BAD_FRAME;
                        } else if (sg.enable == 0U) {
                            G_CUTOUT->allow_disp = 0U;
                            stop_video_session(&st);
                            err = ERR_OK;
                        } else {
                            G_CUTOUT->allow_disp = 1U;
                            err = ERR_OK;
                        }
                    }

                    if (send_ack(sock, hdr.seq, hdr.msg_type, err) <= 0) {
                        break;
                    }
                }

                if (service_timers(sock, &st) <= 0) {
                    break;
                }
            }
        }

        /* Disconnect safety: ALWAYS restore original cluster layer 1 & free resources */
        stop_video_session(&st);
        FN_FR_FD_CLR(sock, fdset, FR_EV_ALL);
        FN_FR_CLOSE(sock);
        FN_FR_DELETE_SET(fdset);
        FN_VTASK_DELAY(2000U);
    }
}

__attribute__((used))
void hook_fb_push_ready(void *fb_node) {
    if (fb_node != (void *)0) {
        uint32_t *fb = *(uint32_t **)((uint8_t *)fb_node + 8U);
        if (G_CUTOUT->mode != 0U) {
            uint32_t t_c0 = FN_XTASK_GET_TICKS();
            apply_cutout_to_fb(fb);
            uint32_t t_cd = FN_XTASK_GET_TICKS() - t_c0;
            G_CUTOUT->cut_ms_acc += t_cd; /* v15 */
            G_CUTOUT->cut_push_acc++;
            if (t_cd > G_CUTOUT->cut_max_ms) { G_CUTOUT->cut_max_ms = t_cd; }
        } else if (G_CUTOUT->restore_cnt != 0U) {
            if (fb != (uint32_t *)0) {
                uint32_t total = FB_STRIDE_PIX * FB_HEIGHT_PIX;
                for (uint32_t i = 0; i < total; i++) {
                    fb[i] |= 0xFF000000U;
                }
                FN_DCACHE_CLEAN((uint32_t)fb, (uint32_t)fb + FB_BYTES);
            }
            G_CUTOUT->restore_cnt--;
        }
        uint32_t fb_addr = (uint32_t)fb;
        if (fb_addr != 0U && is_valid_fb_pool(FN_FB_GET_BASE(), fb_addr)) {
            G_CUTOUT->last_fb = fb_addr;
            __asm__ volatile("" ::: "memory");
            G_CUTOUT->fb_push_seq++;
        }
    }
    FN_FB_PUSH_READY(fb_node);
}

__attribute__((section(".entry"), used))
int32_t hook_ncmlog_init(void) {
    /* 0. Zero shared control block before AWTK/task uses it (boot default allow_disp = 0) */
    zero_bytes((uint8_t *)G_CUTOUT, (uint32_t)sizeof(cutout_ctrl_t));
    G_CUTOUT->thresh = 24U;

    /* 1. Call original q100 ncmlog task-create wrapper (0x2008C1E4) untouched */
    int32_t ret = FN_NCMLOG_INIT();

    /* 2. Spawn vid10010 task (16 KB stack = 4096 words, priority 3) */
    static const char task_name[] = "vid10010";
    FN_XTASK_CREATE(vid10010_task, task_name, 4096U, (void *)0, 3U, (void **)0);

    return ret;
}
