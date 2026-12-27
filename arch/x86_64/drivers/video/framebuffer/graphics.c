#include "graphics.h"
#include <stddef.h>
#include <string.h>
#include "mm/layout.h"
#include "mm/mmio/mmio.h"
#include "mm/malloc/malloc.h"
#include "font.h"
#include <boot/bootinfo.h>

const int GLYPH_W = 8;
const int GLYPH_H = 16;

#define CELL_SW 0
#define CELL_SH 0
#define SCREEN_MARGIN 10

/* Внутренняя глобальная ссылка на информацию о framebuffer */
static framebuffer_info_t *g_fb = NULL;

/* framebuffer: окно MMIO, атрибут WC */
static uint8_t *g_fb_va = NULL;

static uint8_t *g_backbuffer = NULL; // виртуальный буфер для всего экрана

/* изменённые строки [y0, y1) бэкбуфера: y0 — старшие 32 бита, y1 — младшие */
static uint64_t g_dirty = 0;

static cell_t *g_cells = NULL;
static uint64_t g_total_cells = 0;
static grid_t g_grid = {0, 0};

static uint32_t g_cx = 0;
static uint32_t g_cy = 0;

#define TAB_SIZE 8

static void gfx_scroll_cells(void);

/* --------------------------------------------------------------------------- */

static inline point_t glyph_pixel_pos(uint32_t gx, uint32_t gy,
                                      uint32_t Sw, uint32_t Sh,
                                      uint32_t M, uint32_t scale)
{
    if (scale == 0)
        scale = 1;
    uint64_t step_x = (uint64_t)(GLYPH_W + Sw) * scale;
    uint64_t step_y = (uint64_t)(GLYPH_H + Sh) * scale;
    point_t p;
    p.x = (uint32_t)((uint64_t)M + (uint64_t)gx * step_x);
    p.y = (uint32_t)((uint64_t)M + (uint64_t)gy * step_y);
    return p;
}

/* Индекс по координатам клетки (gx,gy) */
static inline uint64_t cell_index(uint32_t gx, uint32_t gy)
{
    return (uint64_t)gy * (uint64_t)g_grid.cols + (uint64_t)gx;
}

static grid_t calc_grid(uint32_t Sw, uint32_t Sh,
                        uint32_t M)
{
    grid_t g;

    uint32_t avail_w = g_fb->width - 2 * M;
    uint32_t avail_h = g_fb->height - 2 * M;

    g.cols = (avail_w + Sw) / (GLYPH_W + Sw);
    g.rows = (avail_h + Sh) / (GLYPH_H + Sh);

    return g;
}

/* проверка границ */
static inline bool in_bounds(int32_t x, int32_t y)
{
    if (!g_fb)
        return false;
    if (x < 0 || y < 0)
        return false;
    if ((uint32_t)x >= g_fb->width || (uint32_t)y >= g_fb->height)
        return false;
    return true;
}

/* пометить строки [y0, y1) как изменённые */
static void gfx_mark_dirty(uint32_t y0, uint32_t y1)
{
    if (!g_fb)
        return;
    if (y1 > g_fb->height)
        y1 = g_fb->height;
    if (y0 >= y1)
        return;

    uint64_t old = __atomic_load_n(&g_dirty, __ATOMIC_RELAXED);
    for (;;)
    {
        uint32_t o0 = (uint32_t)(old >> 32), o1 = (uint32_t)old;
        uint32_t n0 = y0, n1 = y1;
        if (o0 < o1)
        {
            if (o0 < n0)
                n0 = o0;
            if (o1 > n1)
                n1 = o1;
            if (n0 == o0 && n1 == o1)
                return; /* уже покрыто */
        }
        if (__atomic_compare_exchange_n(&g_dirty, &old, ((uint64_t)n0 << 32) | n1, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
    }
}

/* пиксель без пометки dirty */
static void gfx_put_pixel_raw(uint32_t x, uint32_t y, uint32_t color)
{
    if (!g_fb || !g_backbuffer)
        return;
    if (x >= g_fb->width || y >= g_fb->height)
        return;

    uint8_t *ptr = g_backbuffer + y * g_fb->pitch + x * (g_fb->bpp / 8);

    if (g_fb->bpp == 32)
    {
        *(uint32_t *)ptr = color;
    }
    else if (g_fb->bpp == 24)
    {
        ptr[0] = (uint8_t)(color & 0xFF);
        ptr[1] = (uint8_t)((color >> 8) & 0xFF);
        ptr[2] = (uint8_t)((color >> 16) & 0xFF);
    }
}

static void gfx_put_pixel_backbuffer(uint32_t x, uint32_t y, uint32_t color)
{
    gfx_put_pixel_raw(x, y, color);
    gfx_mark_dirty(y, y + 1);
}

static void gfx_clear_backbuffer(void)
{
    if (!g_fb || !g_backbuffer)
        return;

    memset(g_backbuffer, 0, (size_t)g_fb->pitch * g_fb->height);
    gfx_mark_dirty(0, g_fb->height);
}

/* --------------------------------------------------------------------------- */

static void gfx_create_backbuffer(void)
{
    if (!g_fb)
        return;

    size_t size = (size_t)g_fb->pitch * (size_t)g_fb->height;
    g_backbuffer = (uint8_t *)malloc(size);
    if (!g_backbuffer)
        return;

    // очистим буфер чёрным цветом
    memset(g_backbuffer, 0, size);
}

static void gfx_init()
{
    boot_info_t *boot_info = get_boot_info();
    if (!boot_info)
    {
        // Обработка ошибки: boot_info недоступен
        return;
    }
    g_fb = &boot_info->fb;

    /* фреймбуфер в окно MMIO (WC) */
    if (g_fb->addr && g_fb->pitch && g_fb->height)
    {
        uint64_t fb_bytes = (uint64_t)g_fb->pitch * (uint64_t)g_fb->height;

        if (fb_bytes && fb_bytes / g_fb->pitch == g_fb->height)
            g_fb_va = (uint8_t *)mmio_map(g_fb->addr, (size_t)fb_bytes, MMIO_WC);
    }

    g_grid = calc_grid(CELL_SW, CELL_SH, SCREEN_MARGIN);

    if (g_grid.cols == 0 || g_grid.rows == 0)
        return;

    /* проверка переполнения при умножении */
    uint64_t total = (uint64_t)g_grid.cols * (uint64_t)g_grid.rows;
    if (total == 0)
    {
        return;
    }

    size_t need = total * sizeof(cell_t);
    cell_t *buf = (cell_t *)malloc(need);
    if (!buf)
        return;

    /* очистим (по умолчанию пробел и цвет 0) */
    memset(buf, 0, need);

    /* сохраняем в глобальную переменную */
    g_cells = buf;
    g_total_cells = total;

    gfx_create_backbuffer();
    gfx_mark_dirty(0, g_fb->height);
}

// ============================ cell blit ============================

/* глиф в бэкбуфер, при glyph == NULL — заливка цветом */
static void gfx_cell_blit(int x0, int y0, const uint8_t *glyph, uint32_t color)
{
    if (!g_fb || !g_backbuffer)
        return;

    if (g_fb->bpp == 32 && x0 >= 0 && y0 >= 0 &&
        (uint32_t)x0 + GLYPH_W <= g_fb->width && (uint32_t)y0 + GLYPH_H <= g_fb->height)
    {
        uint8_t *row = g_backbuffer + (size_t)y0 * g_fb->pitch + (size_t)x0 * 4;
        for (int r = 0; r < GLYPH_H; r++, row += g_fb->pitch)
        {
            uint32_t *d = (uint32_t *)row;
            if (!glyph)
            {
                for (int c = 0; c < GLYPH_W; c++)
                    d[c] = color;
            }
            else
            {
                uint8_t line = glyph[r];
                for (int c = 0; c < 8; c++)
                    if (line & (0x80u >> c))
                        d[c] = color;
            }
        }
    }
    else
    {
        for (int r = 0; r < GLYPH_H; r++)
        {
            uint8_t line = glyph ? glyph[r] : 0xFF;
            for (int c = 0; c < GLYPH_W; c++)
                if (!glyph || (c < 8 && (line & (0x80u >> c))))
                    gfx_put_pixel_raw((uint32_t)(x0 + c), (uint32_t)(y0 + r), color);
        }
    }

    if (y0 < 0)
        y0 = 0;
    gfx_mark_dirty((uint32_t)y0, (uint32_t)y0 + GLYPH_H);
}

/* перерисовать ячейку из g_cells */
static void gfx_draw_cell(uint32_t gx, uint32_t gy)
{
    if (!g_cells || gx >= g_grid.cols || gy >= g_grid.rows)
        return;

    uint64_t idx = cell_index(gx, gy);
    char ch = g_cells[idx].ch;
    uint32_t color = g_cells[idx].color;
    point_t p = glyph_pixel_pos(gx, gy, CELL_SW, CELL_SH, SCREEN_MARGIN, /*scale*/ 1);

    if (ch == 0)
        gfx_cell_blit((int)p.x, (int)p.y, NULL, color);
    else
        gfx_cell_blit((int)p.x, (int)p.y, font_get_glyph(ch), color);
}

// ============================ char ============================

static void gfx_put_char_position(char ch, uint32_t gx, uint32_t gy, uint32_t color)
{
    if (!g_cells)
        return;
    if (gx >= g_grid.cols || gy >= g_grid.rows)
        return;

    uint64_t idx = cell_index(gx, gy);
    g_cells[idx].ch = ch;
    g_cells[idx].color = color;

    gfx_draw_cell(gx, gy);
}

static void gfx_put_char(char ch, uint32_t color)
{
    if (!g_cells)
        return;
    if (g_grid.cols == 0 || g_grid.rows == 0)
        return;

    /* newline: перейти на начало следующей строки */
    if (ch == '\n')
    {
        g_cx = 0;
        g_cy++;
        if (g_cy >= g_grid.rows)
        {
            gfx_scroll_cells();     /* сдвигаем содержимое вверх */
            g_cy = g_grid.rows - 1; /* остаёмся на последней строке */
        }
        return;
    }

    /* записать символ в текущую позицию */
    if (g_cx >= g_grid.cols || g_cy >= g_grid.rows)
        return; /* вне экрана - ничего не делаем */

    uint64_t idx = cell_index(g_cx, g_cy);
    g_cells[idx].ch = ch;
    g_cells[idx].color = color;
    gfx_draw_cell(g_cx, g_cy);

    g_cx++;
    if (g_cx >= g_grid.cols)
    {
        g_cx = 0;
        g_cy++;
        if (g_cy >= g_grid.rows)
        {
            gfx_scroll_cells();
            g_cy = g_grid.rows - 1;
        }
    }

    // gfx_update_cursor(g_cx, g_cy);
}

// ============================ string ============================

static void gfx_put_string_position(const char *str,
                                    uint32_t gx,
                                    uint32_t gy,
                                    uint32_t color)
{
    if (!g_cells || !str)
        return;
    if (g_grid.cols == 0 || g_grid.rows == 0)
        return;
    if (gx >= g_grid.cols || gy >= g_grid.rows)
        return;

    uint32_t col = gx;
    uint32_t row = gy;
    uint32_t cols = g_grid.cols;

    for (size_t i = 0; str[i]; ++i)
    {
        char c = str[i];

        if (c == '\t')
        {
            /* сколько пробелов до следующего кратного TAB_SIZE */
            uint32_t spaces = TAB_SIZE - (col % TAB_SIZE);
            for (uint32_t s = 0; s < spaces; ++s)
            {
                if (col >= cols)
                    break;
                uint64_t idx = cell_index(col, row);
                g_cells[idx].ch = ' ';
                g_cells[idx].color = color;
                gfx_draw_cell(col, row);
                col++;
            }
        }
        else
        {
            if (col >= cols)
                break;
            uint64_t idx = cell_index(col, row);
            g_cells[idx].ch = c;
            g_cells[idx].color = color;
            gfx_draw_cell(col, row);
            col++;
        }

        if (col >= cols)
            break;
    }
}

static void gfx_scroll_cells_model(void);
static void gfx_scroll_pixels(uint32_t lines);

static void gfx_put_string(const char *str, uint32_t color)
{
    if (!g_cells || !str)
        return;
    if (g_grid.cols == 0 || g_grid.rows == 0)
        return;

    /* картинку сдвигаем один раз в конце; после первой прокрутки ячейки не рисуем */
    uint32_t scrolled = 0;

    for (size_t i = 0; str[i]; ++i)
    {
        char c = str[i];

        if (c == '\n')
        {
            g_cx = 0;
            g_cy++;
            if (g_cy >= g_grid.rows)
            {
                gfx_scroll_cells_model(); /* сдвигаем содержимое вверх */
                scrolled++;
                g_cy = g_grid.rows - 1; /* остаёмся на последней строке */
            }
            continue; /* продолжить обработку следующего символа */
        }

        if (c == '\t')
        {
            int spaces = TAB_SIZE - (g_cx % TAB_SIZE);
            for (int s = 0; s < spaces; ++s)
            {
                if (g_cx < g_grid.cols && g_cy < g_grid.rows)
                {
                    uint64_t idx = cell_index(g_cx, g_cy);
                    g_cells[idx].ch = ' ';
                    g_cells[idx].color = color;
                    if (!scrolled)
                        gfx_draw_cell(g_cx, g_cy);
                }
                g_cx++;
                if (g_cx >= g_grid.cols)
                {
                    g_cx = 0;
                    g_cy++;
                    if (g_cy >= g_grid.rows)
                    {
                        gfx_scroll_cells_model();
                        scrolled++;
                        g_cy = g_grid.rows - 1;
                    }
                }
            }
            continue;
        }

        /* записать символ в текущую позицию (если в видимой области) */
        if (g_cx < g_grid.cols && g_cy < g_grid.rows)
        {
            uint64_t idx = cell_index(g_cx, g_cy);
            g_cells[idx].ch = c;
            g_cells[idx].color = color;
            if (!scrolled)
                gfx_draw_cell(g_cx, g_cy);
        }
        else
        {
            break;
        }

        /* смещение курсора */
        g_cx++;
        if (g_cx >= g_grid.cols)
        {
            g_cx = 0;
            g_cy++;
            if (g_cy >= g_grid.rows)
            {
                gfx_scroll_cells_model();
                scrolled++;
                g_cy = g_grid.rows - 1;
            }
        }
    }

    if (scrolled)
        gfx_scroll_pixels(scrolled);

    // gfx_update_cursor(g_cx, g_cy);
}

// =================================================================

/* прокрутка модели: ячейки и курсор */
static void gfx_scroll_cells_model(void)
{
    if (!g_cells || g_grid.rows == 0 || g_grid.cols == 0)
        return;

    size_t cols = g_grid.cols;
    size_t rows = g_grid.rows;
    size_t row_size = cols * sizeof(cell_t);

    // Сдвигаем все строки вверх на одну
    memmove(g_cells, g_cells + cols, row_size * (rows - 1));

    // Очистка последней строки
    memset(g_cells + (rows - 1) * cols, 0, row_size);

    // Курсор остаётся на последней строке, в начале
    g_cy = rows - 1;
    g_cx = 0;
}

/* сдвиг бэкбуфера на lines строк и перерисовка нижних */
static void gfx_scroll_pixels(uint32_t lines)
{
    if (!g_cells || !g_fb || !g_backbuffer || g_grid.rows == 0 || lines == 0)
        return;

    uint32_t rows = g_grid.rows;
    uint32_t top = SCREEN_MARGIN;
    uint32_t band = rows * GLYPH_H; /* высота текстовой области в пикселях */

    if (lines >= rows || top + band > g_fb->height)
    {
        /* прокручено больше экрана: рисуем заново */
        gfx_clear_backbuffer();
        for (uint32_t gy = 0; gy < rows; ++gy)
            for (uint32_t gx = 0; gx < g_grid.cols; ++gx)
                if (g_cells[cell_index(gx, gy)].ch)
                    gfx_draw_cell(gx, gy);
        return;
    }

    size_t pitch = g_fb->pitch;
    uint8_t *base = g_backbuffer + (size_t)top * pitch;
    size_t shift = (size_t)lines * GLYPH_H;
    memmove(base, base + shift * pitch, (size_t)(band - shift) * pitch);
    memset(base + (size_t)(band - shift) * pitch, 0, shift * pitch);
    gfx_mark_dirty(top, top + band);

    for (uint32_t gy = rows - lines; gy < rows; ++gy)
        for (uint32_t gx = 0; gx < g_grid.cols; ++gx)
            gfx_draw_cell(gx, gy);
}

static void gfx_scroll_cells(void)
{
    gfx_scroll_cells_model();
    gfx_scroll_pixels(1);
}

static void gfx_clear_cells(void)
{
    if (!g_cells || g_total_cells == 0)
        return;

    gfx_clear_backbuffer();

    memset(g_cells, 0, (size_t)g_total_cells * sizeof(cell_t));
    g_cx = 0;
    g_cy = 0;
}

static void gfx_backspace(uint32_t n)
{
    if (!g_cells || g_grid.cols == 0 || g_grid.rows == 0)
        return;

    for (n = n ? n : 1; n; n--)
    {
        if (g_cx == 0)
        {
            if (g_cy == 0)
                break; /* в самом начале - ничего стереть */
            g_cy--;
            g_cx = g_grid.cols - 1;
        }
        else
        {
            g_cx--;
        }

        /* очистить текущую позицию */
        uint64_t idx = cell_index(g_cx, g_cy);
        g_cells[idx].ch = 0;
        g_cells[idx].color = 0;
        gfx_draw_cell(g_cx, g_cy);
    }
}

/* копирует на экран только изменённые строки */
static void gfx_update_screen(void)
{
    if (!g_fb || !g_backbuffer || !g_fb_va)
        return;

    uint64_t d = __atomic_exchange_n(&g_dirty, 0, __ATOMIC_ACQUIRE);
    uint32_t y0 = (uint32_t)(d >> 32), y1 = (uint32_t)d;
    if (y0 >= y1)
        return;

    uint8_t *fb_ptr = g_fb_va;
    size_t off = (size_t)y0 * g_fb->pitch;
    size_t size = (size_t)(y1 - y0) * g_fb->pitch;

    memcpy(fb_ptr + off, g_backbuffer + off, size);

    /* барьер WC-записей */
    mmio_barrier();
}

/* --------------------------------------------------------------------------- */

static void gfx_draw_point(uint32_t x, uint32_t y, uint32_t color)
{
    gfx_put_pixel_backbuffer(x, y, color);
}

/* Алгоритм Брезенхэма для линий (работает в любом направлении) */
static void gfx_draw_line(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t color)
{
    if (!g_fb)
        return;

    int32_t dx = x1 - x0;
    int32_t dy = y1 - y0;

    int32_t sx = (dx >= 0) ? 1 : -1;
    int32_t sy = (dy >= 0) ? 1 : -1;

    int32_t ax = dx >= 0 ? dx : -dx;
    int32_t ay = dy >= 0 ? dy : -dy;

    int32_t x = x0;
    int32_t y = y0;

    if (ax > ay)
    {
        int32_t d = 2 * ay - ax;
        for (int i = 0; i <= ax; ++i)
        {
            if (in_bounds(x, y))
                gfx_draw_point((uint32_t)x, (uint32_t)y, color);
            if (d >= 0)
            {
                y += sy;
                d -= 2 * ax;
            }
            x += sx;
            d += 2 * ay;
        }
    }
    else
    {
        int32_t d = 2 * ax - ay;
        for (int i = 0; i <= ay; ++i)
        {
            if (in_bounds(x, y))
                gfx_draw_point((uint32_t)x, (uint32_t)y, color);
            if (d >= 0)
            {
                x += sx;
                d -= 2 * ay;
            }
            y += sy;
            d += 2 * ax;
        }
    }
}

/* helper: рисует горизонтальную линию [x0..x1] на y (обрезается по экрану) */
static void draw_hline_clipped(int32_t x0, int32_t x1, int32_t y, uint32_t color)
{
    if (!g_fb || !g_backbuffer)
        return;
    if (y < 0 || (uint32_t)y >= g_fb->height)
        return;

    if (x0 > x1)
    {
        int32_t tmp = x0;
        x0 = x1;
        x1 = tmp;
    }

    if (x1 < 0 || (uint32_t)x0 >= g_fb->width)
        return;
    if (x0 < 0)
        x0 = 0;
    if ((uint32_t)x1 >= g_fb->width)
        x1 = (int32_t)g_fb->width - 1;

    uint64_t row_offset = (uint64_t)y * g_fb->pitch;
    gfx_mark_dirty((uint32_t)y, (uint32_t)y + 1);

    if (g_fb->bpp == 32)
    {
        uint32_t *dst = (uint32_t *)(g_backbuffer + row_offset + (uint64_t)x0 * 4);
        uint32_t count = (uint32_t)(x1 - x0 + 1);
        for (uint32_t i = 0; i < count; ++i)
            dst[i] = color;
    }
    else if (g_fb->bpp == 24)
    {
        for (int32_t x = x0; x <= x1; ++x)
        {
            uint8_t *ptr = g_backbuffer + row_offset + (uint64_t)x * 3;
            ptr[0] = (uint8_t)(color & 0xFF);
            ptr[1] = (uint8_t)((color >> 8) & 0xFF);
            ptr[2] = (uint8_t)((color >> 16) & 0xFF);
        }
    }
}

/* Алгоритм средней точки — контур окружности */
static void gfx_draw_circle(int32_t xc, int32_t yc, int32_t radius, uint32_t color)
{
    if (!g_fb)
        return;
    if (radius < 0)
        return;
    int32_t x = 0;
    int32_t y = radius;
    int32_t d = 1 - radius;

    while (x <= y)
    {
        /* симметрия в 8 точках */
        if (in_bounds(xc + x, yc + y))
            gfx_draw_point((uint32_t)(xc + x), (uint32_t)(yc + y), color);
        if (in_bounds(xc - x, yc + y))
            gfx_draw_point((uint32_t)(xc - x), (uint32_t)(yc + y), color);
        if (in_bounds(xc + x, yc - y))
            gfx_draw_point((uint32_t)(xc + x), (uint32_t)(yc - y), color);
        if (in_bounds(xc - x, yc - y))
            gfx_draw_point((uint32_t)(xc - x), (uint32_t)(yc - y), color);
        if (in_bounds(xc + y, yc + x))
            gfx_draw_point((uint32_t)(xc + y), (uint32_t)(yc + x), color);
        if (in_bounds(xc - y, yc + x))
            gfx_draw_point((uint32_t)(xc - y), (uint32_t)(yc + x), color);
        if (in_bounds(xc + y, yc - x))
            gfx_draw_point((uint32_t)(xc + y), (uint32_t)(yc - x), color);
        if (in_bounds(xc - y, yc - x))
            gfx_draw_point((uint32_t)(xc - y), (uint32_t)(yc - x), color);

        x++;
        if (d < 0)
        {
            d += 2 * x + 1;
        }
        else
        {
            y--;
            d += 2 * (x - y) + 1;
        }
    }
}

/* Алгоритм средней точки — заполненная окружность: рисует горизонтальные отрезки между симметричными точками */
static void gfx_fill_circle(int32_t xc, int32_t yc, int32_t radius, uint32_t color)
{
    if (!g_fb)
        return;
    if (radius < 0)
        return;
    int32_t x = 0;
    int32_t y = radius;
    int32_t d = 1 - radius;

    while (x <= y)
    {
        /* рисуем горизонтальные отрезки между симметричными точками */
        draw_hline_clipped(xc - x, xc + x, yc + y, color);
        draw_hline_clipped(xc - x, xc + x, yc - y, color);
        draw_hline_clipped(xc - y, xc + y, yc + x, color);
        draw_hline_clipped(xc - y, xc + y, yc - x, color);

        x++;
        if (d < 0)
        {
            d += 2 * x + 1;
        }
        else
        {
            y--;
            d += 2 * (x - y) + 1;
        }
    }
}

/* Рисует контур прямоугольника (x0,y0)-(x1,y1) */
static void gfx_draw_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t color)
{
    if (!g_fb)
        return;

    /* нормализуем координаты */
    if (x0 > x1)
    {
        int32_t t = x0;
        x0 = x1;
        x1 = t;
    }
    if (y0 > y1)
    {
        int32_t t = y0;
        y0 = y1;
        y1 = t;
    }

    /* если высота нулевая — рисуем горизонтальную линию */
    if (y0 == y1)
    {
        draw_hline_clipped(x0, x1, y0, color);
        return;
    }

    /* если ширина нулевая — рисуем вертикальную линию */
    if (x0 == x1)
    {
        for (int32_t y = y0; y <= y1; ++y)
            if (in_bounds(x0, y))
                gfx_draw_point((uint32_t)x0, (uint32_t)y, color);
        return;
    }

    /* верх и низ */
    draw_hline_clipped(x0, x1, y0, color);
    draw_hline_clipped(x0, x1, y1, color);

    /* левый и правый края (по пикселю) */
    for (int32_t y = y0; y <= y1; ++y)
    {
        if (in_bounds(x0, y))
            gfx_draw_point((uint32_t)x0, (uint32_t)y, color);
        if (in_bounds(x1, y))
            gfx_draw_point((uint32_t)x1, (uint32_t)y, color);
    }
}

/* Заполняет прямоугольник (x0,y0)-(x1,y1) цветом */
static void gfx_fill_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t color)
{
    if (!g_fb)
        return;

    /* нормализуем координаты */
    if (x0 > x1)
    {
        int32_t t = x0;
        x0 = x1;
        x1 = t;
    }
    if (y0 > y1)
    {
        int32_t t = y0;
        y0 = y1;
        y1 = t;
    }

    /* перебираем строки и рисуем отрезки (draw_hline_clipped сам обрежет по X) */
    for (int32_t y = y0; y <= y1; ++y)
    {
        draw_hline_clipped(x0, x1, y, color);
    }
}

/* заполнить весь экран заданным цветом */
static void gfx_clear(uint32_t color)
{
    if (!g_fb)
        return;

    uint32_t h = g_fb->height;
    for (uint32_t y = 0; y < h; ++y)
    {
        draw_hline_clipped(0, (int32_t)g_fb->width - 1, (int32_t)y, color);
    }
}

/* --------------------------------------------------------------------------- */

void gfx_draw_glyph(const uint8_t *glyph, int x0, int y0, uint32_t color, int scale)
{
    if (!glyph)
        return;
    if (scale <= 0)
        scale = 1;

    if (scale == 1)
    {
        /* быстрый путь для scale == 1 */
        gfx_cell_blit(x0, y0, glyph, color);
    }
    else
    {
        /* масштабируем каждый включённый пиксель в квадрат scale x scale */
        for (int row = 0; row < GLYPH_H; row++)
        {
            uint8_t line = glyph[row];
            for (int col = 0; col < 8; col++)
            {
                if (line & (1u << (7 - col)))
                {
                    int base_x = x0 + col * scale;
                    int base_y = y0 + row * scale;
                    for (int dy = 0; dy < scale; ++dy)
                    {
                        for (int dx = 0; dx < scale; ++dx)
                        {
                            gfx_put_pixel_backbuffer((uint32_t)(base_x + dx), (uint32_t)(base_y + dy), color);
                        }
                    }
                }
            }
        }
    }
}

static void gfx_get_grid(uint32_t *cols, uint32_t *rows)
{
    *cols = g_grid.cols;
    *rows = g_grid.rows;
}

const video_ops_t gfx_ops = {
    .name = "framebuffer",
    .init = gfx_init,
    .print_char_position = gfx_put_char_position,
    .print_char = gfx_put_char,
    .print_string_position = gfx_put_string_position,
    .print_string = gfx_put_string,
    .backspace = gfx_backspace,
    .update_cursor = NULL, /* аппаратного курсора нет */
    .get_grid = gfx_get_grid,
    .clean_screen = gfx_clear_cells,
    .clear = gfx_clear,
    .scroll = gfx_scroll_cells,
    .update_screen = gfx_update_screen,
    .draw_point = gfx_draw_point,
    .draw_line = gfx_draw_line,
    .draw_circle = gfx_draw_circle,
    .fill_circle = gfx_fill_circle,
    .draw_rect = gfx_draw_rect,
    .fill_rect = gfx_fill_rect,
};

void gfx_register(void)
{
    video_register(&gfx_ops);
}