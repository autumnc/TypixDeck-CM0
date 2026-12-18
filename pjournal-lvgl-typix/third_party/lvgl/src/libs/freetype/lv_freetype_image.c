/**
 * @file lv_freetype_image.c
 *
 */

/*********************
 *      INCLUDES
 *********************/

#include "../../lvgl.h"
#include "lv_freetype_private.h"

#if LV_USE_FREETYPE

#include "../../core/lv_global.h"

#define font_draw_buf_handlers &(LV_GLOBAL_DEFAULT()->font_draw_buf_handlers)

/*********************
 *      DEFINES
 *********************/

#define CACHE_NAME "FREETYPE_IMAGE"

/**********************
 *      TYPEDEFS
 **********************/

typedef struct lv_freetype_image_cache_data_t {
    FT_UInt glyph_index;
    uint32_t size;

    lv_draw_buf_t * draw_buf;
    lv_image_dsc_t image;      /**< 彩色字形(ARGB8888);有效时 draw_buf 为 NULL*/
    uint8_t * image_data;
} lv_freetype_image_cache_data_t;

/**********************
 *  STATIC PROTOTYPES
 **********************/
static const void * freetype_get_glyph_bitmap_cb(lv_font_glyph_dsc_t * g_dsc, lv_draw_buf_t * draw_buf);

static bool freetype_image_create_cb(lv_freetype_image_cache_data_t * data, void * user_data);
static void freetype_image_free_cb(lv_freetype_image_cache_data_t * node, void * user_data);
static lv_cache_compare_res_t freetype_image_compare_cb(const lv_freetype_image_cache_data_t * lhs,
                                                        const lv_freetype_image_cache_data_t * rhs);

static void freetype_image_release_cb(const lv_font_t * font, lv_font_glyph_dsc_t * g_dsc);
/**********************
 *  STATIC VARIABLES
 **********************/

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

lv_cache_t * lv_freetype_create_draw_data_image(uint32_t cache_size)
{
    lv_cache_ops_t ops = {
        .compare_cb = (lv_cache_compare_cb_t)freetype_image_compare_cb,
        .create_cb = (lv_cache_create_cb_t)freetype_image_create_cb,
        .free_cb = (lv_cache_free_cb_t)freetype_image_free_cb,
    };

    lv_cache_t * draw_data_cache = lv_cache_create(&lv_cache_class_lru_rb_count, sizeof(lv_freetype_image_cache_data_t),
                                                   cache_size, ops);
    lv_cache_set_name(draw_data_cache, CACHE_NAME);

    return draw_data_cache;
}

void lv_freetype_set_cbs_image_font(lv_freetype_font_dsc_t * dsc)
{
    LV_ASSERT_FREETYPE_FONT_DSC(dsc);
    dsc->font.get_glyph_bitmap = freetype_get_glyph_bitmap_cb;
    dsc->font.release_glyph = freetype_image_release_cb;
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static const void * freetype_get_glyph_bitmap_cb(lv_font_glyph_dsc_t * g_dsc, lv_draw_buf_t * draw_buf)
{
    LV_UNUSED(draw_buf);
    const lv_font_t * font = g_dsc->resolved_font;
    lv_freetype_font_dsc_t * dsc = (lv_freetype_font_dsc_t *)font->dsc;
    LV_ASSERT_FREETYPE_FONT_DSC(dsc);

    FT_UInt glyph_index = (FT_UInt)g_dsc->gid.index;

    lv_cache_t * cache = dsc->cache_node->draw_data_cache;

    lv_freetype_image_cache_data_t search_key = {
        .glyph_index = glyph_index,
        .size = dsc->size,
    };

    lv_cache_entry_t * entry = lv_cache_acquire_or_create(cache, &search_key, dsc);

    g_dsc->entry = entry;
    lv_freetype_image_cache_data_t * cache_node = lv_cache_entry_get_data(entry);

    if(g_dsc->format == LV_FONT_GLYPH_FORMAT_IMAGE) return &cache_node->image;
    return cache_node->draw_buf;
}

static void freetype_image_release_cb(const lv_font_t * font, lv_font_glyph_dsc_t * g_dsc)
{
    LV_ASSERT_NULL(font);
    lv_freetype_font_dsc_t * dsc = (lv_freetype_font_dsc_t *)font->dsc;
    lv_cache_release(dsc->cache_node->draw_data_cache, g_dsc->entry, NULL);
    g_dsc->entry = NULL;
}

/*-----------------
 * Cache Callbacks
 *----------------*/

static bool freetype_image_create_cb(lv_freetype_image_cache_data_t * data, void * user_data)
{
    lv_freetype_font_dsc_t * dsc = (lv_freetype_font_dsc_t *)user_data;

    FT_Error error;

    lv_mutex_lock(&dsc->cache_node->face_lock);

    FT_Face face = dsc->cache_node->face;
    int em_ppem = 0;
    lv_freetype_select_font_size(face, dsc->size, &em_ppem);
    FT_Bool color_face = FT_HAS_COLOR(face) != 0;
    FT_Bool lcd_face = !color_face && FT_IS_SCALABLE(face);
    FT_Int32 load_flags = FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL | FT_LOAD_NO_AUTOHINT;
    FT_Render_Mode render_mode = FT_RENDER_MODE_NORMAL;
    if(color_face) load_flags |= FT_LOAD_COLOR;
    else if(lcd_face) {
        load_flags = FT_LOAD_RENDER | FT_LOAD_TARGET_LCD | FT_LOAD_NO_BITMAP;
        render_mode = FT_RENDER_MODE_LCD;
    }
    error = FT_Load_Glyph(face, data->glyph_index, load_flags);
    if(error) {
        FT_ERROR_MSG("FT_Load_Glyph", error);
        lv_mutex_unlock(&dsc->cache_node->face_lock);
        return false;
    }
    error = FT_Render_Glyph(face->glyph, render_mode);
    if(error) {
        FT_ERROR_MSG("FT_Render_Glyph", error);
        lv_mutex_unlock(&dsc->cache_node->face_lock);
        return false;
    }

    FT_Glyph glyph;
    error = FT_Get_Glyph(face->glyph, &glyph);
    if(error) {
        FT_ERROR_MSG("FT_Get_Glyph", error);
        lv_mutex_unlock(&dsc->cache_node->face_lock);
        return false;
    }

    FT_BitmapGlyph glyph_bitmap = (FT_BitmapGlyph)glyph;

    uint16_t box_h = glyph_bitmap->bitmap.rows;         /*Height of the bitmap in [px]*/
    uint16_t box_w = glyph_bitmap->bitmap.width;        /*Width of the bitmap in [px]*/

#if LV_USE_IMGFONT
    /* COLR 彩色字形:FreeType 给的是预乘 alpha 的 BGRA,LVGL 的 ARGB8888
       按直通 alpha 混合,所以这里逐像素还原;内存字节序 B,G,R,A 与
       lv_color32_t 一致。 */
    if(glyph_bitmap->bitmap.pixel_mode == FT_PIXEL_MODE_BGRA) {
        int src_w = box_w;
        int src_h = box_h;
        int dst_w = lv_freetype_scale_metric(src_w, dsc->size, em_ppem);
        int dst_h = lv_freetype_scale_metric(src_h, dsc->size, em_ppem);
        if(dst_w < 1) dst_w = 1;
        if(dst_h < 1) dst_h = 1;
        uint32_t stride = lv_draw_buf_width_to_stride(dst_w, LV_COLOR_FORMAT_ARGB8888);
        uint8_t * buf = lv_malloc((size_t)stride * dst_h);
        if(buf == NULL) {
            FT_Done_Glyph(glyph);
            lv_mutex_unlock(&dsc->cache_node->face_lock);
            return false;
        }
        const uint8_t * src = glyph_bitmap->bitmap.buffer;
        const int src_pitch = glyph_bitmap->bitmap.pitch;
        for(int y = 0; y < dst_h; ++y) {
            /* Box-filter the source pixels under each target pixel.  Identical
               to a 1:1 copy when the strike already matches the text size;
               otherwise this downscales the fixed strike (e.g. 136px -> ~20px). */
            int y0 = (int)((int64_t)y * src_h / dst_h);
            int y1 = (int)((int64_t)(y + 1) * src_h / dst_h);
            if(y1 <= y0) y1 = y0 + 1;
            uint8_t * drow = buf + (size_t)y * stride;
            for(int x = 0; x < dst_w; ++x) {
                int x0 = (int)((int64_t)x * src_w / dst_w);
                int x1 = (int)((int64_t)(x + 1) * src_w / dst_w);
                if(x1 <= x0) x1 = x0 + 1;
                uint32_t sb = 0, sg = 0, sr = 0, sa = 0, n = 0;
                for(int sy = y0; sy < y1; ++sy) {
                    const uint8_t * s = src + (size_t)sy * src_pitch + (size_t)x0 * 4;
                    for(int sx = x0; sx < x1; ++sx, s += 4) {
                        sb += s[0];
                        sg += s[1];
                        sr += s[2];
                        sa += s[3];
                        ++n;
                    }
                }
                uint8_t * d = drow + (size_t)x * 4;
                uint32_t a = (sa + n / 2) / n;
                if(a == 0) {
                    d[0] = d[1] = d[2] = d[3] = 0;
                    continue;
                }
                uint32_t pb = (sb + n / 2) / n;
                uint32_t pg = (sg + n / 2) / n;
                uint32_t pr = (sr + n / 2) / n;
                uint32_t b = (pb * 255 + a / 2) / a;
                uint32_t g = (pg * 255 + a / 2) / a;
                uint32_t r = (pr * 255 + a / 2) / a;
                d[0] = (uint8_t)(b > 255 ? 255 : b);
                d[1] = (uint8_t)(g > 255 ? 255 : g);
                d[2] = (uint8_t)(r > 255 ? 255 : r);
                d[3] = (uint8_t)a;
            }
        }
        lv_memzero(&data->image, sizeof(data->image));
        data->image.header.magic = LV_IMAGE_HEADER_MAGIC;
        data->image.header.cf = LV_COLOR_FORMAT_ARGB8888;
        data->image.header.w = dst_w;
        data->image.header.h = dst_h;
        data->image.header.stride = stride;
        data->image.data = buf;
        data->image.data_size = stride * dst_h;
        data->image_data = buf;
        data->draw_buf = NULL;
        FT_Done_Glyph(glyph);
        lv_mutex_unlock(&dsc->cache_node->face_lock);
        return true;
    }
#endif

    if(lcd_face && glyph_bitmap->bitmap.pixel_mode == FT_PIXEL_MODE_LCD) {
        /* LCD bitmap: 3 interleaved coverage bytes (R,G,B) per pixel, pitch may be padded. */
        uint16_t lcd_w = glyph_bitmap->bitmap.width / 3;
        uint32_t lcd_stride = lv_draw_buf_width_to_stride(lcd_w * 3, LV_COLOR_FORMAT_A8);
        data->draw_buf = lv_draw_buf_create_ex(font_draw_buf_handlers, lcd_w * 3, box_h,
                                               LV_COLOR_FORMAT_A8, lcd_stride);
        data->image_data = NULL;
        if(data->draw_buf == NULL) {
            FT_Done_Glyph(glyph);
            lv_mutex_unlock(&dsc->cache_node->face_lock);
            return false;
        }
        const uint8_t * src = glyph_bitmap->bitmap.buffer;
        int src_pitch = glyph_bitmap->bitmap.pitch;
        for(int y = 0; y < box_h; ++y) {
            lv_memcpy((uint8_t *)(data->draw_buf->data) + (size_t)y * lcd_stride,
                      src + (size_t)y * src_pitch, (size_t)lcd_w * 3);
        }
    }
    else {
        uint32_t stride = lv_draw_buf_width_to_stride(box_w, LV_COLOR_FORMAT_A8);
        data->draw_buf = lv_draw_buf_create_ex(font_draw_buf_handlers, box_w, box_h, LV_COLOR_FORMAT_A8, stride);
        data->image_data = NULL;

        for(int y = 0; y < box_h; ++y) {
            lv_memcpy((uint8_t *)(data->draw_buf->data) + y * stride, glyph_bitmap->bitmap.buffer + y * box_w,
                      box_w);
        }
    }

    FT_Done_Glyph(glyph);

    lv_mutex_unlock(&dsc->cache_node->face_lock);

    return true;
}
static void freetype_image_free_cb(lv_freetype_image_cache_data_t * data, void * user_data)
{
    LV_UNUSED(user_data);
    if(data->image_data) lv_free(data->image_data);
    if(data->draw_buf) lv_draw_buf_destroy(data->draw_buf);
}
static lv_cache_compare_res_t freetype_image_compare_cb(const lv_freetype_image_cache_data_t * lhs,
                                                        const lv_freetype_image_cache_data_t * rhs)
{
    if(lhs->glyph_index != rhs->glyph_index) {
        return lhs->glyph_index > rhs->glyph_index ? 1 : -1;
    }
    if(lhs->size != rhs->size) {
        return lhs->size > rhs->size ? 1 : -1;
    }
    return 0;
}

#endif /*LV_USE_FREETYPE*/
