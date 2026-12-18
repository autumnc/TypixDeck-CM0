/**
 * @file lv_draw_sw_letter.c
 *
 */

/*********************
 *      INCLUDES
 *********************/
#include "blend/lv_draw_sw_blend_private.h"
#include "../lv_draw_label_private.h"
#include "../lv_draw_private.h"
#include "lv_draw_sw.h"
#if LV_USE_DRAW_SW

#include "../../display/lv_display.h"
#include "../../misc/lv_area_private.h"
#include "../../misc/lv_math.h"
#include "../../misc/lv_assert.h"
#include "../../misc/lv_area.h"
#include "../../misc/lv_style.h"
#include "../../font/lv_font.h"
#include "../../core/lv_refr_private.h"
#include "../../stdlib/lv_string.h"

/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/

static void /* LV_ATTRIBUTE_FAST_MEM */ draw_letter_cb(lv_draw_unit_t * draw_unit, lv_draw_glyph_dsc_t * glyph_draw_dsc,
                                                       lv_draw_fill_dsc_t * fill_draw_dsc, const lv_area_t * fill_area);
static void draw_letter_lcd(lv_draw_unit_t * draw_unit, const lv_draw_glyph_dsc_t * glyph_draw_dsc);
static inline uint8_t lcd_mix_src(uint8_t fg, uint8_t bg, uint32_t src_a);
static inline uint8_t lcd_mix_cov(uint8_t fg, uint8_t bg, uint8_t cov, lv_opa_t opa);

/**********************
 *  STATIC VARIABLES
 **********************/

/**********************
 *  GLOBAL VARIABLES
 **********************/

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

void lv_draw_sw_label(lv_draw_unit_t * draw_unit, const lv_draw_label_dsc_t * dsc, const lv_area_t * coords)
{
    if(dsc->opa <= LV_OPA_MIN) return;

    LV_PROFILER_BEGIN;
    lv_draw_label_iterate_characters(draw_unit, dsc, coords, draw_letter_cb);
    LV_PROFILER_END;
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static void LV_ATTRIBUTE_FAST_MEM draw_letter_cb(lv_draw_unit_t * draw_unit, lv_draw_glyph_dsc_t * glyph_draw_dsc,
                                                 lv_draw_fill_dsc_t * fill_draw_dsc, const lv_area_t * fill_area)
{
    if(glyph_draw_dsc) {
        switch(glyph_draw_dsc->format) {
            case LV_FONT_GLYPH_FORMAT_NONE: {
#if LV_USE_FONT_PLACEHOLDER
                    /* Draw a placeholder rectangle*/
                    lv_draw_border_dsc_t border_draw_dsc;
                    lv_draw_border_dsc_init(&border_draw_dsc);
                    border_draw_dsc.opa = glyph_draw_dsc->opa;
                    border_draw_dsc.color = glyph_draw_dsc->color;
                    border_draw_dsc.width = 1;
                    lv_draw_sw_border(draw_unit, &border_draw_dsc, glyph_draw_dsc->bg_coords);
#endif
                }
                break;
            case LV_FONT_GLYPH_FORMAT_A1:
            case LV_FONT_GLYPH_FORMAT_A2:
            case LV_FONT_GLYPH_FORMAT_A4:
            case LV_FONT_GLYPH_FORMAT_A8: {
                    lv_area_t mask_area = *glyph_draw_dsc->letter_coords;
                    mask_area.x2 = mask_area.x1 + lv_draw_buf_width_to_stride(lv_area_get_width(&mask_area), LV_COLOR_FORMAT_A8) - 1;
                    lv_draw_sw_blend_dsc_t blend_dsc;
                    lv_memzero(&blend_dsc, sizeof(blend_dsc));
                    blend_dsc.color = glyph_draw_dsc->color;
                    blend_dsc.opa = glyph_draw_dsc->opa;
                    lv_draw_buf_t * draw_buf = glyph_draw_dsc->glyph_data;
                    blend_dsc.mask_buf = draw_buf->data;
                    blend_dsc.mask_area = &mask_area;
                    blend_dsc.mask_stride = draw_buf->header.stride;
                    blend_dsc.blend_area = glyph_draw_dsc->letter_coords;
                    blend_dsc.mask_res = LV_DRAW_SW_MASK_RES_CHANGED;

                    lv_draw_sw_blend(draw_unit, &blend_dsc);
                }
                break;
            case LV_FONT_GLYPH_FORMAT_A8_LCD: {
                    draw_letter_lcd(draw_unit, glyph_draw_dsc);
                }
                break;
            case LV_FONT_GLYPH_FORMAT_IMAGE: {
#if LV_USE_IMGFONT
                    lv_draw_image_dsc_t img_dsc;
                    lv_draw_image_dsc_init(&img_dsc);
                    img_dsc.rotation = 0;
                    img_dsc.scale_x = LV_SCALE_NONE;
                    img_dsc.scale_y = LV_SCALE_NONE;
                    img_dsc.opa = glyph_draw_dsc->opa;
                    img_dsc.src = glyph_draw_dsc->glyph_data;
                    lv_draw_sw_image(draw_unit, &img_dsc, glyph_draw_dsc->letter_coords);
#endif
                }
                break;
            default:
                break;
        }

    }

    if(fill_draw_dsc && fill_area) {
        lv_draw_sw_fill(draw_unit, fill_draw_dsc, fill_area);
    }
}

static inline uint8_t lcd_mix_src(uint8_t fg, uint8_t bg, uint32_t src_a)
{
    if(src_a == 0) return bg;
    if(src_a >= 255) return fg;
    return (uint8_t)LV_UDIV255((uint32_t)fg * src_a + (uint32_t)bg * (255 - src_a));
}

static inline uint8_t lcd_mix_cov(uint8_t fg, uint8_t bg, uint8_t cov, lv_opa_t opa)
{
    return lcd_mix_src(fg, bg, LV_UDIV255((uint32_t)cov * opa));
}

static void draw_letter_lcd(lv_draw_unit_t * draw_unit, const lv_draw_glyph_dsc_t * glyph_draw_dsc)
{
    lv_opa_t opa = glyph_draw_dsc->opa;
    if(opa <= LV_OPA_MIN) return;
    lv_draw_buf_t * mask_buf = glyph_draw_dsc->glyph_data;
    if(mask_buf == NULL || mask_buf->data == NULL) return;

    lv_layer_t * layer = draw_unit->target_layer;
    lv_area_t blend_area;
    if(!lv_area_intersect(&blend_area, glyph_draw_dsc->letter_coords, draw_unit->clip_area)) return;
    if(!lv_area_intersect(&blend_area, &blend_area, &layer->buf_area)) return;

    int32_t mask_w = (int32_t)mask_buf->header.w / 3;
    int32_t mask_h = (int32_t)mask_buf->header.h;
    if(mask_w <= 0 || mask_h <= 0) return;

    lv_area_t mask_box = *glyph_draw_dsc->letter_coords;
    mask_box.x2 = mask_box.x1 + mask_w - 1;
    mask_box.y2 = mask_box.y1 + mask_h - 1;
    if(!lv_area_intersect(&blend_area, &blend_area, &mask_box)) return;

    int32_t w = lv_area_get_width(&blend_area);
    int32_t h = lv_area_get_height(&blend_area);
    int32_t mask_x = blend_area.x1 - glyph_draw_dsc->letter_coords->x1;
    int32_t mask_y = blend_area.y1 - glyph_draw_dsc->letter_coords->y1;
    const uint8_t * mask = (const uint8_t *)mask_buf->data +
                           (size_t)mask_y * mask_buf->header.stride +
                           (size_t)mask_x * 3;
    uint32_t mask_stride = mask_buf->header.stride;

    uint8_t * dest = lv_draw_layer_go_to_xy(layer, blend_area.x1 - layer->buf_area.x1,
                                            blend_area.y1 - layer->buf_area.y1);
    uint32_t dest_stride = layer->draw_buf->header.stride;
    uint8_t fr = glyph_draw_dsc->color.red;
    uint8_t fg = glyph_draw_dsc->color.green;
    uint8_t fb = glyph_draw_dsc->color.blue;

    if(layer->color_format == LV_COLOR_FORMAT_ARGB8888) {
        for(int32_t y = 0; y < h; ++y) {
            const uint8_t * s = mask + (size_t)y * mask_stride;
            lv_color32_t * d = (lv_color32_t *)(dest + (size_t)y * dest_stride);
            for(int32_t x = 0; x < w; ++x, s += 3) {
                uint8_t cov_r = s[0];
                uint8_t cov_g = s[1];
                uint8_t cov_b = s[2];
                if(!(cov_r | cov_g | cov_b)) continue;
                uint32_t sr = LV_UDIV255((uint32_t)cov_r * opa);
                uint32_t sg = LV_UDIV255((uint32_t)cov_g * opa);
                uint32_t sb = LV_UDIV255((uint32_t)cov_b * opa);
                lv_color32_t * px = &d[x];
                if(px->alpha >= 255) {
                    px->red = lcd_mix_src(fr, px->red, sr);
                    px->green = lcd_mix_src(fg, px->green, sg);
                    px->blue = lcd_mix_src(fb, px->blue, sb);
                }
                else {
                    uint32_t da = px->alpha;
                    uint32_t sa = (sr + sg + sb + 1) / 3;
                    uint32_t res_a = sa + LV_UDIV255(da * (255 - sa));
                    if(res_a == 0) continue;
                    uint32_t out_r = ((uint32_t)fr * sr + (uint32_t)px->red * da * (255 - sr) / 255) / res_a;
                    uint32_t out_g = ((uint32_t)fg * sg + (uint32_t)px->green * da * (255 - sg) / 255) / res_a;
                    uint32_t out_b = ((uint32_t)fb * sb + (uint32_t)px->blue * da * (255 - sb) / 255) / res_a;
                    px->red = out_r > 255 ? 255 : (uint8_t)out_r;
                    px->green = out_g > 255 ? 255 : (uint8_t)out_g;
                    px->blue = out_b > 255 ? 255 : (uint8_t)out_b;
                    px->alpha = res_a > 255 ? 255 : (uint8_t)res_a;
                }
            }
        }
    }
    else if(layer->color_format == LV_COLOR_FORMAT_RGB565) {
        for(int32_t y = 0; y < h; ++y) {
            const uint8_t * s = mask + (size_t)y * mask_stride;
            uint8_t * d = dest + (size_t)y * dest_stride;
            for(int32_t x = 0; x < w; ++x, s += 3) {
                uint8_t cov_r = s[0];
                uint8_t cov_g = s[1];
                uint8_t cov_b = s[2];
                if(!(cov_r | cov_g | cov_b)) continue;
                uint8_t * p = d + (size_t)x * 2;
                uint16_t v = (uint16_t)(p[0] | (p[1] << 8));
                uint8_t r5 = (uint8_t)((v >> 11) & 0x1F);
                uint8_t g6 = (uint8_t)((v >> 5) & 0x3F);
                uint8_t b5 = (uint8_t)(v & 0x1F);
                uint8_t bg_r = (uint8_t)((r5 << 3) | (r5 >> 2));
                uint8_t bg_g = (uint8_t)((g6 << 2) | (g6 >> 4));
                uint8_t bg_b = (uint8_t)((b5 << 3) | (b5 >> 2));
                uint8_t r8 = lcd_mix_cov(fr, bg_r, cov_r, opa);
                uint8_t g8 = lcd_mix_cov(fg, bg_g, cov_g, opa);
                uint8_t b8 = lcd_mix_cov(fb, bg_b, cov_b, opa);
                uint16_t out = (uint16_t)((((uint16_t)r8 * 31 + 127) / 255 << 11) |
                                          (((uint16_t)g8 * 63 + 127) / 255 << 5) |
                                          (((uint16_t)b8 * 31 + 127) / 255));
                p[0] = (uint8_t)(out & 0xFF);
                p[1] = (uint8_t)(out >> 8);
            }
        }
    }
    else if(layer->color_format == LV_COLOR_FORMAT_XRGB8888 || layer->color_format == LV_COLOR_FORMAT_RGB888) {
        uint32_t px_size = layer->color_format == LV_COLOR_FORMAT_RGB888 ? 3 : 4;
        for(int32_t y = 0; y < h; ++y) {
            const uint8_t * s = mask + (size_t)y * mask_stride;
            uint8_t * d = dest + (size_t)y * dest_stride;
            for(int32_t x = 0; x < w; ++x, s += 3) {
                uint8_t cov_r = s[0];
                uint8_t cov_g = s[1];
                uint8_t cov_b = s[2];
                if(!(cov_r | cov_g | cov_b)) continue;
                uint8_t * p = d + (size_t)x * px_size;
                p[0] = lcd_mix_cov(fb, p[0], cov_b, opa);
                p[1] = lcd_mix_cov(fg, p[1], cov_g, opa);
                p[2] = lcd_mix_cov(fr, p[2], cov_r, opa);
            }
        }
    }
}

#endif /*LV_USE_DRAW_SW*/
