/*
 * Battle stage (wide view): the battle in front of the place where it
 * happens, in the style of SNES role-playing games.
 *
 * At the first frame of a battle the stage is built once from the field
 * map that is still loaded:
 *  - the ground ahead of the player in perspective (mode-7 like), from the
 *    real metatiles (grass, sand, water, paths), solid blocks replaced by
 *    the most common ground around;
 *  - solid things (trees, rocks, signs, walls) as upright cards at their map
 *    position, far to near, a clearing left where the Pokemon stand;
 *  - a sky (outside) or darkness (caves, rooms), haze in the distance, a
 *    far tree line outside, soft shadows ("platforms") under the Pokemon;
 *  - softened a little.
 * Every battle frame: the GBA picture is drawn with BG3 (the GBA battle
 * background) hidden and the backdrop keyed; key pixels get the stage
 * (faded like the palettes) and the field weather drawn over it
 * (rain, sandstorm, ash, snow, fog, sun) - behind the Pokemon, always on.
 * The healthboxes go to the top corners, the text windows (BG0) to the
 * edges like in the field.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "global.h"
#include "main.h"
#include "fieldmap.h"
#include "palette.h"
#include "field_weather.h"
#include "metatile_behavior.h"
#include "task.h"
#include "constants/map_types.h"
#include "constants/weather.h"
#include "constants/battle.h"
extern u32 gBattleTypeFlags;

#include "port/port.h"
#include "port/port_config.h"
#include "port/port_view.h"
#include "port/ppu/include/cpu/mode1.h"

#define W PORT_WIDE_W
#define H PORT_WIDE_H
#define HOR 96          /* horizon line */
#define CAM_H 30.0f     /* camera height (map pixels) */
#define FOC 220.0f      /* focal length */
/* The GBA battle picture (field: BG1/BG2 and the sprites) is drawn as a
 * 320x160 picture from GBA x -40 and shown 1.5x: GBA (gx, gy) is at
 * ((gx + 40) * 1.5, gy * 1.5 + 56) - the field over the whole width, GBA
 * line 112 (top of the message box) at the top of the text windows. */
#define FW 320
#define FH 160
#define FX0 40
#define FY 56
/* the battle boxes sit this much higher than the GBA's band (0.2.10): the
 * back sprites' art ends 1-2 lines above the band, the boxes now close that
 * gap (Mike) */
#define BOX_LIFT 4
#define SX(gx) (((gx) + FX0) * 3 / 2)
#define SY(gy) ((gy) * 3 / 2 + FY)
/* backdrop key (alpha 0): the stage's mean colour with low bits no palette
 * colour has, so sprites blended with the backdrop (Water Gun bubbles, ...)
 * get a fitting colour */
static u32 sKey = 0x00FF00FFu;
#define KEY sKey

extern s16 gPortOamX[128], gPortOamY[128];
extern u16 gPortOamTag[128];
u16 PortMapGetBlockWide(int x, int y);
extern int gPortAnimBg, gPortBgMon[2];   /* src/battle_anim.c */
void LZ77UnCompWram(const void *src, void *dest);

static u32 sStage[H][W];
static int sState;      /* 0 none, 1 built (in battle) */
static int sSky;        /* 0 sky, 1 dark */
static int sWeather;
static u32 sFrame;

/* ---- tileset access ------------------------------------------------- */

/* [0] the map's own tilesets, [1] a connected map's other ones (the stage
 * at a map border: Mike, 0.3.12); metatile ids 1024.. are [1]'s */
static u8 sTilesS[2][2][512 * 32];
static u32 sPalS[2][16][16];
static const struct MapLayout *sLayoutS[2];
static int sCtx;
#define sTiles sTilesS[sCtx]
#define sPal sPalS[sCtx]
static u32 *sMeta[2048][2];   /* 16x16 ABGR, [0] whole block, [1] card */
static u16 sBase;             /* ground used under solid blocks */
static u32 sBaseImg[256];

static u32 Abgr(u16 c)
{
    u32 r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

static void LoadTileset(const struct Tileset *t, int which)
{
    if (!t)
        return;
    if (t->isCompressed)
        LZ77UnCompWram(t->tiles, sTiles[which]);
    else
        memcpy(sTiles[which], t->tiles, sizeof(sTiles[which]));
}

static void DrawTile(u32 *dst, u16 e, int opaque)
{
    int tid = e & 0x3FF, pal = e >> 12, x, y;
    const u8 *t = tid < 512 ? sTiles[0] + tid * 32 : sTiles[1] + (tid - 512) * 32;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            int sx = (e & 0x400) ? 7 - x : x, sy = (e & 0x800) ? 7 - y : y;
            u8 b = t[sy * 4 + sx / 2];
            u8 ci = (sx & 1) ? b >> 4 : b & 15;
            if (ci)
                dst[y * 16 + x] = sPal[pal][ci];
            else if (opaque && !(dst[y * 16 + x] >> 24))
                dst[y * 16 + x] = sPal[0][0];
        }
}

static const u16 *MetatileEntries(u16 id)
{
    const struct MapLayout *l = sLayoutS[id >= 1024];
    id &= 1023;
    if (id < NUM_METATILES_IN_PRIMARY)
        return l->primaryTileset->metatiles + id * 8;
    return l->secondaryTileset->metatiles + (id - NUM_METATILES_IN_PRIMARY) * 8;
}

/* kind 0: the whole block, opaque; 1: a card (the ground taken out) */
static int TopPixels(u16 id);
static const u32 *Meta(u16 id, int kind)
{
    static const int ofs[4] = {0, 8, 128, 136};
    u32 *img;
    int i, k;
    if (id >= 2048 || (id >= 1024 && !sLayoutS[1]))
        id = 0;
    if (sMeta[id][kind])
        return sMeta[id][kind];
    sCtx = id >= 1024;
    img = calloc(256, 4);
    if (!img)
        return sBaseImg;
    /* an upright card of a thing drawn on its top layer (a rock in the
     * water, a tree): that layer alone - no water or ground around it
     * (Mike, 0.3.12) */
    if (kind == 1 && TopPixels(id) >= 24) {
        for (i = 0; i < 4; i++)
            DrawTile(img + ofs[i], MetatileEntries(id)[4 + i], 0);
        sMeta[id][kind] = img;
        return img;
    }
    for (k = 0; k < 2; k++)
        for (i = 0; i < 4; i++)
            DrawTile(img + ofs[i], MetatileEntries(id)[k * 4 + i], kind == 0 && k == 0);
    if (kind == 1) /* the ground in the card is not part of the thing */
        for (i = 0; i < 256; i++)
            if (img[i] == sBaseImg[i])
                img[i] = 0;
    sMeta[id][kind] = img;
    return img;
}

static u16 sTopPix[2048];   /* top layer pixels + 1, 0 = not counted */

static void FreeMeta(void)
{
    int i;
    memset(sTopPix, 0, sizeof(sTopPix));
    for (i = 0; i < 2048; i++) {
        free(sMeta[i][0]); free(sMeta[i][1]);
        sMeta[i][0] = sMeta[i][1] = NULL;
    }
}

u16 PortMapGetBlockWideL(int x, int y, const struct MapLayout **from);
static void LoadLayout(int ctx, const struct MapLayout *l)
{
    int i, c, old = sCtx;
    sCtx = ctx;
    sLayoutS[ctx] = l;
    LoadTileset(l->primaryTileset, 0);
    LoadTileset(l->secondaryTileset, 1);
    for (i = 0; i < 16; i++) {
        const struct Tileset *t = i < NUM_PALS_IN_PRIMARY ? l->primaryTileset : l->secondaryTileset;
        for (c = 0; c < 16; c++)
            sPal[i][c] = t ? Abgr(t->palettes[i][c]) : 0;
    }
    sCtx = old;
}
#define LoadAlt(from) LoadLayout(1, from)
/* a block, with bit 16 set when it is a connected map's with other
 * tilesets (then its metatile is MID() 1024.. ) */
static u32 BlockAt(int x, int y)
{
    const struct MapLayout *from = NULL;
    u32 b = PortMapGetBlockWideL(x, y, &from);
    const struct MapLayout *l = gMapHeader.mapLayout;
    if (b == MAPGRID_UNDEFINED || !from || (from->primaryTileset == l->primaryTileset &&
                                           from->secondaryTileset == l->secondaryTileset))
        return b;
    if (!sLayoutS[1])
        LoadAlt(from);
    if (sLayoutS[1]->primaryTileset != from->primaryTileset || sLayoutS[1]->secondaryTileset != from->secondaryTileset)
        return b;   /* a third set: as ours (rare) */
    return b | 0x10000u;
}
#define MID(b) ((u16)(((b) & 0x3FF) | (((b) >> 16) << 10)))

static u16 AttrOf(u16 mid)
{
    const struct MapLayout *l = sLayoutS[mid >= 1024];
    const struct Tileset *t;
    mid &= 1023;
    if (!l)
        return 0;
    t = mid < NUM_METATILES_IN_PRIMARY ? l->primaryTileset : l->secondaryTileset;
    if (!t || !t->metatileAttributes)
        return 0;
    return t->metatileAttributes[mid < NUM_METATILES_IN_PRIMARY ? mid : mid - NUM_METATILES_IN_PRIMARY];
}

static int Solid(u32 block)
{
    return (block & MAPGRID_COLLISION_MASK) != 0;
}

/* pixels of the metatile's top layer (0..256) */
static int TopPixels(u16 id)
{
    u16 *cache = sTopPix;
    int i, x, y, n = 0;
    if (id >= 2048 || (id >= 1024 && !sLayoutS[1]))
        return 0;
    if (cache[id])
        return cache[id] - 1;
    sCtx = id >= 1024;
    for (i = 0; i < 4; i++) {
        u16 e = MetatileEntries(id)[4 + i];
        int tid = e & 0x3FF;
        const u8 *t = tid < 512 ? sTiles[0] + tid * 32 : sTiles[1] + (tid - 512) * 32;
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++) {
                u8 b = t[y * 4 + x / 2];
                n += ((x & 1) ? b >> 4 : b & 15) != 0;
            }
    }
    cache[id] = (u16)(n + 1);
    return n;
}

/* What a block is on the stage (Mike, 0.3.3): only things that stand up
 * (trees, bushes, houses, signs, fences, rocks) become upright cards; ledges,
 * banks and edges stay flat on the ground with their own picture; in caves
 * and rooms the solid mass around becomes a rock wall. */
static float sCamX, sCamY, sFx, sFy, sRx, sRy; /* camera, forward, right */

enum { K_GROUND, K_FLAT, K_CARD, K_WALL };
#define KR 64
static u8 sKind[KR * 2][KR * 2];
static int sKx, sKy, sDark;

static int Behavior(u32 b)
{
    return AttrOf(MID(b)) & 0xFF;
}

static int IsWaterB(u32 b)
{
    return b != MAPGRID_UNDEFINED && MetatileBehavior_IsSurfableWaterOrUnderwater((u8)Behavior(b));
}

static int OpenB(u32 b)   /* walkable or water: not a solid thing */
{
    return b != MAPGRID_UNDEFINED && (!Solid(b) || (Behavior(b) >= 0x38 && Behavior(b) <= 0x3F));
}

static int ClassifyBlock(int bx, int by)
{
    u32 b = BlockAt(bx, by);
    int beh, top, open = 0, water = 0, k;
    static const s8 d4[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    if (b == MAPGRID_UNDEFINED)
        return sDark ? K_WALL : K_GROUND;
    if (!Solid(b))
        return K_GROUND;
    beh = Behavior(b);
    if (beh >= 0x38 && beh <= 0x3F)   /* ledges */
        return K_FLAT;
    top = TopPixels(MID(b));
    for (k = 0; k < 4; k++) {
        u32 n = BlockAt(bx + d4[k][0], by + d4[k][1]);
        open += OpenB(n);
        water += IsWaterB(n);
    }
    if (sDark)   /* caves, rooms: lone rocks stand, the rest is the wall */
        return open >= 3 ? K_CARD : K_WALL;
    if (top >= 40)   /* art on the top layer: trees, signs, fences, rocks in water */
        return K_CARD;
    if (water)   /* banks and shores */
        return K_FLAT;
    {   /* one block thin across the view (edges, cliff rims): flat */
        u32 a, c;
        if (sFy != 0) {
            a = BlockAt(bx, by - 1); c = BlockAt(bx, by + 1);
        } else {
            a = BlockAt(bx - 1, by); c = BlockAt(bx + 1, by);
        }
        if (OpenB(a) && OpenB(c))
            return K_FLAT;
    }
    return K_CARD;
}

static void ClassifyAll(int px, int py)
{
    int x, y;
    sKx = px - KR; sKy = py - KR;
    for (y = 0; y < KR * 2; y++)
        for (x = 0; x < KR * 2; x++)
            sKind[y][x] = (u8)ClassifyBlock(sKx + x, sKy + y);
}

static int KindAt(int bx, int by)
{
    bx -= sKx; by -= sKy;
    if (bx < 0 || by < 0 || bx >= KR * 2 || by >= KR * 2)
        return sDark ? K_WALL : K_CARD;
    return sKind[by][bx];
}

/* ---- building the stage ---------------------------------------------- */

static u32 Mix(u32 a, u32 b, int t) /* t/256 of b */
{
    u32 ra = a & 255, ga = (a >> 8) & 255, ba = (a >> 16) & 255;
    u32 rb = b & 255, gb = (b >> 8) & 255, bb = (b >> 16) & 255;
    return 0xFF000000u | (((ba * (256 - t) + bb * t) >> 8) << 16) | (((ga * (256 - t) + gb * t) >> 8) << 8) |
           ((ra * (256 - t) + rb * t) >> 8);
}


static u32 GroundAt(float wx, float wy)
{
    int ix = (int)wx, iy = (int)wy;
    int bx = ix >> 4, by = iy >> 4;
    u32 b = BlockAt(bx, by);
    const u32 *img;
    int k = KindAt(bx, by);
    if (b == MAPGRID_UNDEFINED || k == K_CARD || k == K_WALL)
        img = Meta(sBase, 0);
    else
        img = Meta(MID(b), 0);
    return img[(iy & 15) * 16 + (ix & 15)];
}

static u32 SkyAt(int y)
{
    int t = y * 256 / HOR;
    if (sSky)
        return Mix(0xFF080808u, 0xFF283038u, t);
    return Mix(0xFFF09658u, 0xFFFFECD2u, t); /* ABGR: blue to pale */
}

static u32 HazeColor(void)
{
    return sSky ? 0xFF181818u : 0xFFFFECD2u;
}

static float sWallD[W];   /* the cave wall's distance per column (0: none) */

static void DrawCard(const u32 *img, int w, int h, float sx, float sy, float s, int haze)
{
    float d = FOC / s;
    int dw = (int)(w * s), dh = (int)(h * s), x, y;
    int x0 = (int)(sx - dw / 2.0f), y0 = (int)(sy - dh);
    if (dw < 1 || dh < 1 || dw > 2000)
        return;
    for (y = 0; y < dh; y++) {
        int yy = y0 + y, iy = y * h / dh;
        if (yy < 0 || yy >= H)
            continue;
        for (x = 0; x < dw; x++) {
            int xx = x0 + x;
            u32 c;
            if (xx < 0 || xx >= W || (sWallD[xx] > 0 && d > sWallD[xx]))
                continue;
            c = img[iy * w + x * w / dw];
            if (c >> 24)
                sStage[yy][xx] = haze ? Mix(c, HazeColor(), haze) : c;
        }
    }
}

static void Shadow(int cx, int cy, int rx, int ry)
{
    int x, y;
    for (y = -ry; y <= ry; y++)
        for (x = -rx; x <= rx; x++) {
            float d = (float)(x * x) / (rx * rx) + (float)(y * y) / (ry * ry);
            int yy = cy + y, xx = cx + x;
            if (d >= 1.0f || yy < 0 || yy >= H || xx < 0 || xx >= W)
                continue;
            sStage[yy][xx] = Mix(sStage[yy][xx], 0xFF102010u, (int)(110 * (1.0f - d)));
        }
}

static void Soften(void)
{
    static u32 tmp[H][W];
    int x, y;
    memcpy(tmp, sStage, sizeof(tmp));
    for (y = 1; y < H - 1; y++)
        for (x = 1; x < W - 1; x++) {
            u32 r = 0, g = 0, b = 0;
            int dx, dy;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    u32 c = tmp[y + dy][x + dx];
                    int wgt = (dx == 0 && dy == 0) ? 4 : (dx == 0 || dy == 0) ? 2 : 1;
                    r += (c & 255) * wgt; g += ((c >> 8) & 255) * wgt; b += ((c >> 16) & 255) * wgt;
                }
            sStage[y][x] = 0xFF000000u | ((b >> 4) << 16) | ((g >> 4) << 8) | (r >> 4);
        }
}

struct Card { float d, sx, sy, s; u16 id[4]; u8 w, h; };

static int CmpCard(const void *a, const void *b)
{
    float da = ((const struct Card *)a)->d, db = ((const struct Card *)b)->d;
    return da < db ? 1 : da > db ? -1 : 0;
}

static void BakeWeather(void);
static u32 sStageW[H][W];      /* the stage with the weather tint */

/* Caves and rooms: the solid mass around as a rock wall, cast per column
 * (the nearest wall block along the column's ray, its picture stood up) */
#define WALL_H 44.0f
#define WALL_MIN 150.0f
/* Caves: two rows of the cave intro's rocks (the battle start scenery)
 * standing above the horizon, the back row smaller and darker, tinted with
 * the colour of the cave's own walls; the floor stays the map (Mike's
 * variant B, 0.3.12) */
extern const u8 gBattleEnvironmentAnimTiles_Cave[], gBattleEnvironmentAnimTilemap_Cave[],
    gBattleEnvironmentPalette_Cave[];
static void CaveRocks(int px, int py)
{
    static u8 tiles[0x4000];
    static u16 map[32 * 32], pal[3 * 16];
    static u32 rk[256 * 64];
    u32 r = 0, g = 0, b = 0, n = 0, lr = 0, lg = 0, lb = 0, ln = 0;
    int x, y, row0 = -1, row1 = -1, rh, i, k;

    if (((gBattleEnvironmentAnimTiles_Cave[1] | gBattleEnvironmentAnimTiles_Cave[2] << 8 |
          gBattleEnvironmentAnimTiles_Cave[3] << 16)) > sizeof(tiles))
        return;
    LZ77UnCompWram(gBattleEnvironmentAnimTiles_Cave, tiles);
    LZ77UnCompWram(gBattleEnvironmentAnimTilemap_Cave, map);
    LZ77UnCompWram(gBattleEnvironmentPalette_Cave, pal);
    for (y = 0; y < 32; y++)
        for (x = 0; x < 32; x++)
            if (map[y * 32 + x] & 0x3FF) {
                if (row0 < 0) row0 = y;
                row1 = y;
            }
    if (row0 < 0)
        return;
    rh = (row1 - row0 + 1) * 8;
    if (rh > 64)
        rh = 64;
    for (y = 0; y < rh; y++)
        for (x = 0; x < 256; x++) {
            u16 e = map[(row0 + y / 8) * 32 + x / 8];
            int tid = e & 0x3FF, p = (e >> 12) - 2, sx = (e & 0x400) ? 7 - (x & 7) : (x & 7),
                sy = (e & 0x800) ? 7 - (y & 7) : (y & 7), ci;
            u8 v = tid * 32 + sy * 4 + sx / 2 < (int)sizeof(tiles) ? tiles[tid * 32 + sy * 4 + sx / 2] : 0;
            ci = (sx & 1) ? v >> 4 : v & 15;
            rk[y * 256 + x] = (ci && p >= 0 && p < 3) ? Abgr(pal[p * 16 + ci]) : 0;
        }
    /* the walls' colour here, and the rocks' own average */
    for (y = -10; y <= 10; y++)
        for (x = -10; x <= 10; x++)
            if (KindAt(px + x, py + y) == K_WALL) {
                u32 bl = BlockAt(px + x, py + y);
                const u32 *m = Meta(bl == MAPGRID_UNDEFINED ? sBase : MID(bl), 0);
                for (i = 0; i < 256; i += 7) {
                    r += m[i] & 255; g += (m[i] >> 8) & 255; b += (m[i] >> 16) & 255; n++;
                }
            }
    for (i = 0; i < 256 * rh; i++)
        if (rk[i]) {
            lr += rk[i] & 255; lg += (rk[i] >> 8) & 255; lb += (rk[i] >> 16) & 255; ln++;
        }
    if (n && ln) {   /* each channel scaled from the rocks' average to the walls' */
        u32 tr = r / n, tg = g / n, tb = b / n, ar = lr / ln + 1, ag = lg / ln + 1, ab = lb / ln + 1;
        for (i = 0; i < 256 * rh; i++)
            if (rk[i]) {
                u32 cr = (rk[i] & 255) * tr / ar, cg = ((rk[i] >> 8) & 255) * tg / ag, cb = ((rk[i] >> 16) & 255) * tb / ab;
                rk[i] = 0xFF000000u | (cb > 255 ? 255 : cb) << 16 | (cg > 255 ? 255 : cg) << 8 | (cr > 255 ? 255 : cr);
            }
    }
    for (k = 1; k >= 0; k--) {   /* back row first */
        float sc = k ? 1.0f : 1.5f;
        int base = HOR + (k ? -10 : 8), shade = k ? 120 : 30, off = k ? 97 : 0, dh = (int)(rh * sc);
        for (y = 0; y < dh; y++) {
            int yy = base - dh + y, sy = (int)(y / sc);
            if (yy < 0 || yy >= H)
                continue;
            for (x = 0; x < W; x++) {
                u32 c = rk[sy * 256 + ((int)((x + off) / sc)) % 256];
                if (c >> 24)
                    sStage[yy][x] = Mix(c, 0xFF000000u, shade);
            }
        }
    }
}

static void CaveWalls(void)
{
    int x, y;
    for (x = 0; x < W; x++) {
        float lat1 = (x - W / 2) / FOC, d, hitD = 0;
        float wx = 0, wy = 0;
        u16 hit = 0;
        for (d = 16; d < 900; d += 1.5f) {
            int k;
            wx = sCamX + sFx * d + sRx * lat1 * d;
            wy = sCamY + sFy * d + sRy * lat1 * d;
            k = KindAt((int)floorf(wx / 16), (int)floorf(wy / 16));
            if (k == K_WALL && d >= WALL_MIN) {
                hit = BlockAt((int)floorf(wx / 16), (int)floorf(wy / 16));
                hitD = d;
                break;
            }
        }
        if (!hitD) {   /* nothing: darkness down to the far ground */
            continue;
        }
        sWallD[x] = hitD;
        {
            float s = FOC / hitD;
            int foot = (int)(HOR + CAM_H * s), top = (int)(HOR + (CAM_H - WALL_H) * s);
            int hz = hitD < 80 ? 0 : hitD > 780 ? 150 : (int)((hitD - 80) * 150 / 700);
            /* along the wall: the coordinate that runs across the hit face */
            float fx = wx - floorf(wx / 16) * 16, fy = wy - floorf(wy / 16) * 16;
            int u = (fx < 1.5f || fx > 14.5f) ? (int)fy : (int)fx;
            const u32 *img = Meta(hit == MAPGRID_UNDEFINED ? sBase : MID(hit), 0);
            if (foot >= H) foot = H - 1;
            for (y = HOR + 1; y < top && y < H; y++)   /* nothing seen over the wall */
                sStage[y][x] = SkyAt(HOR);
            for (y = top < 0 ? 0 : top; y <= foot; y++) {
                float hgt = CAM_H - (y - HOR) / s;   /* height over the ground */
                int v = 15 - (((int)hgt) & 15);
                u32 c = img[v * 16 + (u & 15)];
                /* darker towards the foot, a lighter rim on top */
                int shade = (int)(hgt * 90 / WALL_H);
                c = Mix(c, 0xFF000000u, 110 - shade);
                sStage[y][x] = hz ? Mix(c, HazeColor(), hz) : c;
            }
        }
    }
}

static void Build(void)
{
    const struct MapLayout *l = gMapHeader.mapLayout;
    struct ObjectEvent *pl = &gObjectEvents[gPlayerAvatar.objectEventId];
    static struct Card cards[1500];
    static u8 used[96][96];
    int n = 0, x, y, i, px = pl->currentCoords.x, py = pl->currentCoords.y;
    int counts[2048] = {0}, best = 0;

    sSky = gMapHeader.mapType == MAP_TYPE_UNDERGROUND || gMapHeader.mapType == MAP_TYPE_INDOOR ||
           gMapHeader.mapType == MAP_TYPE_SECRET_BASE;
    sWeather = GetCurrentWeather();
#ifndef __vita__
    if (getenv("PKR_STAGE_WEATHER"))
        sWeather = atoi(getenv("PKR_STAGE_WEATHER"));
#endif
    FreeMeta();
    sLayoutS[1] = NULL;
    LoadLayout(0, l);
    /* the ground under solid things: the most common walkable block nearby */
    for (y = -10; y <= 10; y++)
        for (x = -10; x <= 10; x++) {
            u32 b = BlockAt(px + x, py + y);
            if (b != MAPGRID_UNDEFINED && !Solid(b))
                counts[MID(b)]++;
        }
    for (i = 0; i < 2048; i++)
        if (counts[i] > counts[best])
            best = i;
    sBase = (u16)best;
    memset(sBaseImg, 0, sizeof(sBaseImg));
    memcpy(sBaseImg, Meta(sBase, 0), sizeof(sBaseImg));

    /* the camera behind the player, looking where the player looks */
    /* never south: the ground's tiles would stand on their heads (Mike,
     * 0.2.10) - looking south the camera looks north instead */
    switch (pl->facingDirection) {
    case DIR_WEST: sFx = -1; sFy = 0; break;
    case DIR_EAST: sFx = 1; sFy = 0; break;
    default: sFx = 0; sFy = -1; break;
    }
    sRx = -sFy; sRy = sFx;
    sCamX = px * 16 + 8 - sFx * 24;
    sCamY = py * 16 + 8 - sFy * 24;
    sDark = sSky;
    ClassifyAll(px, py);
    memset(sWallD, 0, sizeof(sWallD));

    /* sky and ground */
    for (y = 0; y < H; y++) {
        if (y <= HOR) {
            for (x = 0; x < W; x++)
                sStage[y][x] = SkyAt(y);
            continue;
        }
        {
            float d = CAM_H * FOC / (y - HOR);
            int hz = d < 80 ? 0 : d > 780 ? 150 : (int)((d - 80) * 150 / 700);
            for (x = 0; x < W; x++) {
                float lat = (x - W / 2) * d / FOC;
                u32 c = GroundAt(sCamX + sFx * d + sRx * lat, sCamY + sFy * d + sRy * lat);
                sStage[y][x] = hz ? Mix(c, HazeColor(), hz) : c;
            }
        }
    }

    if (gMapHeader.mapType == MAP_TYPE_UNDERGROUND)
        CaveRocks(px, py);
    else if (sDark)
        CaveWalls();

    /* a far tree line on the horizon (outside) */
    if (!sSky) {
        u16 tree[4] = {0, 0, 0, 0};
        int found = 0;
        for (y = -12; y <= 12 && !found; y++)
            for (x = -12; x <= 12 && !found; x++) {
                u32 a = BlockAt(px + x, py + y), b = BlockAt(px + x + 1, py + y);
                u32 c = BlockAt(px + x, py + y + 1), e = BlockAt(px + x + 1, py + y + 1);
                if (Solid(a) && Solid(b) && Solid(c) && Solid(e) && a != MAPGRID_UNDEFINED &&
                    MID(a) != MID(b)) {
                    tree[0] = MID(a); tree[1] = MID(b); tree[2] = MID(c); tree[3] = MID(e);
                    found = 1;
                }
            }
        if (found) {
            static u32 img[32 * 32];
            int k;
            for (k = 0; k < 4; k++) {
                const u32 *m = Meta(tree[k], 1);
                for (y = 0; y < 16; y++)
                    memcpy(img + ((k / 2) * 16 + y) * 32 + (k & 1) * 16, m + y * 16, 64);
            }
            for (k = 0; k < 2; k++) {
                float dist = k ? 450.0f : 700.0f, s = FOC / dist;
                int step = (int)(32 * s * 0.8f) + 1;
                for (x = -step + k * step / 2; x < W + step; x += step)
                    DrawCard(img, 32, 32, (float)x, HOR + CAM_H * s, s, k ? 90 : 130);
            }
        }
    }

#ifndef __vita__
    if (getenv("PKR_STAGE_DUMP")) {
        for (y = -12; y <= 12; y++) {
            char line[64];
            for (x = -14; x <= 14; x++) {
                u32 b = BlockAt(px + x, py + y);
                u16 a = AttrOf(MID(b));
                int beh = a & 0xFF, lay = (a >> 12) & 3;
                char c = "._CW"[KindAt(px + x, py + y)];
                (void)a; (void)beh; (void)lay; (void)b;
                line[x + 14] = (x == 0 && y == 0) ? '@' : c;
            }
            line[29] = 0;
            fprintf(stderr, "[stage] %s\n", line);
        }
    }
#endif
    /* solid blocks ahead as upright cards (2x2 groups like trees) */
    memset(used, 0, sizeof(used));
    for (y = -40; y < 40; y++)
        for (x = -40; x < 40; x++) {
            int bx = px + x, by = py + y, w = 1, h = 1, k;
            u32 b = BlockAt(bx, by);
            float cx, cy, rx, ry, d, lat;
            if (used[y + 48][x + 48] || b == MAPGRID_UNDEFINED || KindAt(bx, by) != K_CARD)
                continue;
            if (x + 1 < 40 && !used[y + 48][x + 49] && KindAt(bx + 1, by) == K_CARD)
                w = 2;
            if (y + 1 < 40 && KindAt(bx, by + 1) == K_CARD && (w == 1 || KindAt(bx + 1, by + 1) == K_CARD))
                h = 2;
            for (k = 0; k < w * h; k++)
                used[y + 48 + k / w][x + 48 + k % w] = 1;
            /* foot of the card: bottom middle, seen from the camera */
            cx = bx * 16 + w * 8; cy = by * 16 + h * 16;
            rx = cx - sCamX; ry = cy - sCamY;
            /* the card faces the camera: its foot is the edge nearest to it */
            d = rx * sFx + ry * sFy;
            lat = rx * sRx + ry * sRy;
            if (sFy < 0) d -= 0; else if (sFy > 0) d -= h * 16 - 2; else d -= 8;
            if (d < 40.0f)
                continue;
            /* the clearing where the Pokemon stand */
            if (d < 170.0f && lat > -110.0f && lat < 120.0f)
                continue;
            if (n >= (int)(sizeof(cards) / sizeof(cards[0])))
                continue;
            cards[n].d = d;
            cards[n].s = FOC / d;
            cards[n].sx = W / 2 + lat * cards[n].s;
            cards[n].sy = HOR + CAM_H * cards[n].s;
            cards[n].w = (u8)w; cards[n].h = (u8)h;
            for (k = 0; k < 4; k++)
                cards[n].id[k] = MID(BlockAt(bx + (k & 1) * (w - 1), by + (k >> 1) * (h - 1)));
            if (w == 1 && h == 2) { cards[n].id[1] = cards[n].id[2]; }
            n++;
        }
    qsort(cards, n, sizeof(cards[0]), CmpCard);
    for (i = 0; i < n; i++) {
        static u32 img[32 * 32];
        int w = cards[i].w, h = cards[i].h, k, hz;
        if (cards[i].sx + w * 8 * cards[i].s < 0 || cards[i].sx - w * 8 * cards[i].s > W)
            continue;
        for (k = 0; k < w * h; k++) {
            const u32 *m = Meta(cards[i].id[w == 1 && h == 2 ? (k ? 2 : 0) : k], 1);
            for (y = 0; y < 16; y++)
                memcpy(img + ((k / w) * 16 + y) * (w * 16) + (k % w) * 16, m + y * 16, 64);
        }
        hz = cards[i].d < 80 ? 0 : cards[i].d > 780 ? 150 : (int)((cards[i].d - 80) * 150 / 700);
        DrawCard(img, w * 16, h * 16, cards[i].sx, cards[i].sy, cards[i].s, hz);
    }
    Soften();
    (void)Shadow;   /* the shadows follow the figures now: Shadows() */
    BakeWeather();
    sState = 1;
    gPortAnimBg = gPortBgMon[0] = gPortBgMon[1] = 0;
}

/* ---- every battle frame ---------------------------------------------- */

void CB2_InitBattleInternal(void);
void BattleMainCB2(void);
extern int gPortBattleIntro;   /* src/battle/anim/battle_intro.c */
extern int gPortViewBattle;    /* port_view.c: battle window layout */
extern int gPortDexPage;       /* src/pokedex.c */

/* after loading a savestate: build the stage again */
void PortStage_Reset(void)
{
    sState = 0;
}

const u32 *PortStage_StageImage(void)
{
    return &sStageW[0][0];
}

static int StageWanted(void)
{
    return gPortConfig.viewMode == PORT_VIEW_FULL && gMain.inBattle && gMapHeader.mapLayout &&
           gMapHeader.mapType != MAP_TYPE_UNDERWATER;
}

int PortStage_BeginFrame(void)
{
    /* the battle itself (not its bag, party or summary screens) */
    if (!StageWanted() || (gMain.callback2 != BattleMainCB2 && gMain.callback2 != CB2_InitBattleInternal)) {
        if (!StageWanted())
            sState = 0;
        virtuappu_mode1_backdrop_key = 0;
        return 0;
    }
    if (!sState)
        Build();
    sFrame++;
    return 1;
}

static int IsHud(int i)
{
    return gPortOamTag[i] >= 55039 && gPortOamTag[i] <= 55061;   /* healthboxes, party balls */
}

static void ClearKnobs(void)
{
    int b, i;
    for (b = 0; b < 4; b++) {
        virtuappu_mode1_bg_screen_override[b] = 0;
        virtuappu_mode1_bg_dx[b] = virtuappu_mode1_bg_dy[b] = 0;
        virtuappu_mode1_bg_region_count[b] = 0;
        virtuappu_mode1_bg_clip_on[b] = 1;     /* off unless opened below */
        virtuappu_mode1_bg_clip_x0[b] = virtuappu_mode1_bg_clip_x1[b] = 0;
        virtuappu_mode1_bg_clip_y0[b] = virtuappu_mode1_bg_clip_y1[b] = 0;
    }
    virtuappu_mode1_backdrop_key = KEY;
    virtuappu_mode1_line_mask = NULL;
    virtuappu_mode1_win_dx = virtuappu_mode1_win_dy = 0;
    virtuappu_mode1_win_port = 1;
    virtuappu_mode1_win_stretch_x = 0;
    virtuappu_mode1_line_dy = 0;
    virtuappu_mode1_obj_port = 1;
    for (i = 0; i < 128; i++) {
        virtuappu_mode1_obj_base_x[i] = gPortOamX[i];
        virtuappu_mode1_obj_base_y[i] = gPortOamY[i];
        virtuappu_mode1_obj_dx[i] = 0;
        virtuappu_mode1_obj_dy[i] = 0;
    }
}

static u8 sUiObj[128];
static s16 sUiDx[128], sUiDy[128];
static virtuappu_mode1_region sReg[VIRTUAPPU_MODE1_MAX_REGIONS];
static int sRegCount;

/* Where the text windows (BG0 regions) and the sprites of the windows and
 * the healthboxes go in the wide frame; they are drawn GBA sized (UI pass)
 * and copied there. */
static void ObjBox(int i, int *x, int *y, int *w, int *h);

static void PlanUi(void)
{
    int i;
    ClearKnobs();
    gPortViewBattle = 1;
    PortView_PlaceWindows();
    gPortViewBattle = 0;
    sRegCount = virtuappu_mode1_bg_region_count[0];
    memcpy(sReg, virtuappu_mode1_bg_regions[0], sizeof(sReg[0]) * sRegCount);
    /* the foes' boxes as a block 8 px from the left edge, ours 8 px from
     * the right one (double battles: the second foe's box lies further
     * left on the GBA - its edge was cut off; Mike, 0.3.12) */
    /* fixed references - the boxes' resting places on the GBA (battle_interface.c
     * sub_8043F44) - so a box sliding in moves on the screen too (with live
     * edges it stood still and jumped: Mike, 0.3.12 stutter) */
    int dbl = (gBattleTypeFlags & BATTLE_TYPE_DOUBLE) != 0;
    int minL = dbl ? 0 : 12, minT = dbl ? 3 : 14, maxR = dbl ? 255 : 254;
#ifndef __vita__
    if (getenv("PKR_HUD_LOG") && Port_FrameCounter() % 10 == 0)
        fprintf(stderr, "[hud] f%u L%d T%d R%d\n", Port_FrameCounter(), minL, minT, maxR);
#endif
    for (i = 0; i < 128; i++) {
        sUiObj[i] = 0;
        if (IsHud(i)) {
            /* the foe's healthbox top left, ours bottom right over the
             * text windows */
            sUiObj[i] = 1;
            if (gPortOamX[i] < PORT_GBA_W / 2) {
                sUiDx[i] = (s16)(8 - minL);
                sUiDy[i] = (s16)(8 - minT);
            } else {
                sUiDx[i] = (s16)(W - 8 - maxR);
                sUiDy[i] = (s16)(SY(112) - 6 - 110 - BOX_LIFT);   /* same gap over the lifted boxes */
            }
        } else if (PortView_SpriteInWindow(i)) {
            sUiObj[i] = 1;
            sUiDx[i] = virtuappu_mode1_obj_dx[i];
            sUiDy[i] = virtuappu_mode1_obj_dy[i];
        }
    }
}

/* BG1/BG2 across the whole width: the intro scenery, and the moves'
 * pictures on them (backgrounds, sand, waves, ...) unless a battler's
 * picture is there (Mike, 0.3.3) */
static int sFillWas[4], sFillNow[4];
static int Wide(int b)
{
    if (gPortDexPage)   /* the caught Pokemon's dex page: GBA sized (Mike, 0.3.11) */
        return 0;
    if (sFillWas[b])   /* a full picture: the fill pass mirrors it at the sides (Mike, 0.3.14) */
        return 0;
    if (b == 3)
        return 1;
    /* a battler's picture on it: GBA wide even with a move background on
     * BG3 - else the copy repeats at the far edge (Psychic with the outer
     * places: a second Pikachu at the left; 0.3.13) */
    return gPortBattleIntro || !gPortBgMon[b - 1];
}

/* A move's picture is 240x160 in a 256x256 map: outside it, the GBA
 * picture again (not the unused map columns and rows) */
static void WrapRegions(int b, int ys, int h)
{
    static const int cx[4] = {0, FX0, FX0 + PORT_GBA_W, FW}, cdx[3] = {FX0 - PORT_GBA_W, FX0, FX0 + PORT_GBA_W};
    int rows[4], rdy[3], i, j, n = 0;
    rows[0] = 0; rows[1] = ys; rows[2] = ys + PORT_GBA_H; rows[3] = h;
    rdy[0] = ys - PORT_GBA_H; rdy[1] = ys; rdy[2] = ys + PORT_GBA_H;
    for (j = 0; j < 3; j++)
        for (i = 0; i < 3; i++) {
            virtuappu_mode1_region *g = &virtuappu_mode1_bg_regions[b][n];
            if (rows[j] >= rows[j + 1] || rows[j] >= h)
                continue;
            g->x0 = cx[i]; g->x1 = cx[i + 1];
            g->y0 = rows[j]; g->y1 = rows[j + 1] < h ? rows[j + 1] : h;
            g->dx = cdx[i]; g->dy = rdy[j];
            n++;
        }
    virtuappu_mode1_bg_dx[b] = virtuappu_mode1_bg_dy[b] = 0;
    virtuappu_mode1_bg_region_count[b] = n;
}

static void FieldKnobs(int noObj)
{
    int b, i;
    ClearKnobs();
    /* BG3 too while a move's background replaces the battle one there
     * (fadetobg: Crunch's dark, Extreme Speed's lines ...) */
    for (b = 1; b <= (gPortAnimBg ? 3 : 2); b++) {
        virtuappu_mode1_bg_dx[b] = -FX0 & 511;
        virtuappu_mode1_bg_clip_y1[b] = FH;
        /* the GBA picture; the intro scenery (a repeating band) as wide
         * as the screen */
        virtuappu_mode1_bg_clip_x0[b] = Wide(b) ? 0 : FX0;
        virtuappu_mode1_bg_clip_x1[b] = Wide(b) ? FW : FX0 + PORT_GBA_W;
        if (Wide(b) && !gPortBattleIntro)
            WrapRegions(b, 0, FH);
    }
    /* the intro scenery (BG1) is drawn by the port in layers (IntroRows) */
    if (gPortBattleIntro && !noObj)
        virtuappu_mode1_bg_clip_x1[1] = 0;
#ifndef __vita__
    if (getenv("PKR_STAGE_BGOFF"))
        virtuappu_mode1_bg_clip_x1[atoi(getenv("PKR_STAGE_BGOFF"))] = 0;
#endif
    virtuappu_mode1_win_dx = FX0;
    for (i = 0; i < 128; i++) {
        virtuappu_mode1_obj_dx[i] = FX0;
        if (sUiObj[i] || noObj)
            virtuappu_mode1_obj_dy[i] = 4000;
    }
}

/* Pass 1: the field (BG1/BG2 and the sprites but the healthboxes and the
 * sprites of the text windows), GBA sized but 320 wide. */
void PortStage_FieldPass(int *w, int *h)
{
    PlanUi();
#ifndef __vita__
    if (getenv("PKR_STAGE_OAM") && Port_FrameCounter() == (u32)atoi(getenv("PKR_STAGE_OAM"))) {
        extern u8 gHostOam[];
        int i;
        for (i = 0; i < 128; i++) {
            u16 a0 = gHostOam[i * 8] | (gHostOam[i * 8 + 1] << 8);
            if ((a0 & 0x300) == 0x200) continue;
            fprintf(stderr, "[oam] %d x=%d y=%d tag=%u ui=%d\n", i, gPortOamX[i], gPortOamY[i], gPortOamTag[i], sUiObj[i]);
        }
    }
#endif
    FieldKnobs(0);
    /* Present hides the rows under the text band (y >= 112, alpha 0);
     * row 112 stays rendered: the Vita's Scale3x compares its colours
     * with row 111's. Not while the intro scenery or the dex page is
     * drawn over them (performance, 0.3.17). */
    if (!gPortDexPage && !gPortBattleIntro) {
        static u8 mask[FH];
        if (!mask[0])
            memset(mask, 1, 113);
        virtuappu_mode1_line_mask = mask;
    }
    *w = FW;
    *h = FH;
}

/* The UI/HUD passes are used only where Present copies from them (the
 * windows' regions, the boxes of the UI sprites): only those lines are
 * rendered (performance, 0.3.17). */
static u8 sLineMask[PORT_GBA_H];

static void MaskRows(int y0, int h)
{
    int y;
    for (y = y0 < 0 ? 0 : y0; y < y0 + h && y < PORT_GBA_H; y++)
        sLineMask[y] = 1;
}

static void MaskObjs(int hudOnly)
{
    int i, ox, oy, ow, oh;
    for (i = 0; i < 128; i++) {
        if (!sUiObj[i] || (hudOnly && !IsHud(i)))
            continue;
        ObjBox(i, &ox, &oy, &ow, &oh);
        if (ow > 0 && oh > 0)
            MaskRows(oy, oh);
    }
}

/* Pass 2: BG0 and the window/healthbox sprites, GBA sized (240x160). */
void PortStage_UiPass(void)
{
    int i;
    ClearKnobs();
    virtuappu_mode1_bg_clip_on[0] = 0;
    for (i = 0; i < 128; i++)
        if (!sUiObj[i])
            virtuappu_mode1_obj_dy[i] = 4000;
    memset(sLineMask, 0, sizeof(sLineMask));
    for (i = 0; i < sRegCount; i++)
        MaskRows(sReg[i].y0 - sReg[i].dy, sReg[i].y1 - sReg[i].y0);
    MaskObjs(0);
    virtuappu_mode1_line_mask = sLineMask;
}

static void ObjBox(int i, int *x, int *y, int *w, int *h);
static const u32 *sHudPix;   /* the healthboxes alone (3rd pass) or NULL */

/* Pass 3, only while a window lies over a healthbox (the switch question's
 * Yes/No box over ours): the healthboxes alone, so that they show whole
 * at their own place. Returns 0 when not needed. */
int PortStage_HudPass(void)
{
    int i, need = 0, x, y;
    for (i = 0; i < 128 && !need; i++) {
        int ox, oy, ow, oh;
        if (!sUiObj[i] || !IsHud(i))
            continue;
        ObjBox(i, &ox, &oy, &ow, &oh);
        for (y = oy; y < oy + oh && !need; y += 4)
            for (x = ox; x < ox + ow && !need; x += 4)
                need = PortView_InWindow(x, y);
    }
    if (!need)
        return 0;
    ClearKnobs();   /* every BG clipped away */
    for (i = 0; i < 128; i++)
        if (!sUiObj[i] || !IsHud(i))
            virtuappu_mode1_obj_dy[i] = 4000;
    memset(sLineMask, 0, sizeof(sLineMask));
    MaskObjs(1);
    virtuappu_mode1_line_mask = sLineMask;
    return 1;
}

/* after the HUD pass: the lines not rendered as a rendered empty line
 * reads (nothing but the keyed backdrop: no pixel with alpha) */
void PortStage_HudClearRows(u32 *pix, int pitch)
{
    int y;
    for (y = 0; y < PORT_GBA_H; y++)
        if (!sLineMask[y])
            memset(pix + y * pitch, 0, PORT_GBA_W * sizeof(u32));
}

void PortStage_SetHudPixels(const u32 *pix)
{
    sHudPix = pix;
}

/* Pass 1b, while the intro scenery slides in: the scenery alone (no
 * sprites), copied down to the bottom of the screen (Mike, 0.3.3). */
static const u32 *sIntroPix;
static int sIntroOn;   /* the intro's layers are running */

int PortStage_IntroPass(void)
{
    if (!gPortBattleIntro || gPortDexPage)
        return 0;
    FieldKnobs(1);
    virtuappu_mode1_bg_clip_x1[2] = 0;   /* BG1 alone */
    return 1;
}

void PortStage_SetIntroPixels(const u32 *pix)
{
    sIntroPix = pix;
    if (!pix)
        sIntroOn = 0;
}

/* Pass 1c, while a move's background is up: BG1/BG2 alone over the whole
 * screen (GBA lines -38..143), put on the stage. */
#define BGFILL_DY 38
#define BGFILL_H 182
static u32 sFillStage[H][W];
static int sFill;

int PortStage_BgFillPass(int *h)
{
    int b, i;
    int full[4] = {0, 0, 0, 0}, any = 0;
    extern u8 gHostIo[], gHostVram[];
    sFill = 0;
    memcpy(sFillWas, sFillNow, sizeof(sFillWas));
    memset(sFillNow, 0, sizeof(sFillNow));
    if (gPortDexPage || gPortBattleIntro)
        return 0;
    /* a picture over the whole GBA screen on BG1 / BG2 (backgrounds of
     * moves, Attract's hearts, ...): its tile map is (nearly) all set */
    for (b = 1; b <= 3; b++) {
        u16 cnt = gHostIo[8 + b * 2] | (gHostIo[9 + b * 2] << 8);
        const u16 *map = (const u16 *)(gHostVram + ((cnt >> 8) & 31) * 0x800);
        int n = 0, tx, ty;
        if (!(gHostIo[1] & (1 << b)) || (b < 3 && gPortBgMon[b - 1]) || (b == 3 && !gPortAnimBg))
            continue;
        for (ty = 0; ty < 20; ty++)
            for (tx = 0; tx < 30; tx++)
                n += (map[ty * 32 + tx] & 0x3FF) != 0;
        if (n >= 540)
            full[b] = any = sFillNow[b] = 1;
    }
    if (!any)
        return 0;
    ClearKnobs();
    for (b = 1; b <= 3; b++)
        if (full[b])
            WrapRegions(b, BGFILL_DY, BGFILL_H);
    virtuappu_mode1_win_dx = FX0;
    virtuappu_mode1_win_dy = BGFILL_DY;
    for (i = 0; i < 128; i++)
        virtuappu_mode1_obj_dy[i] = 4000;
    *h = BGFILL_H;
    return 1;
}

void PortStage_SetBgFillPixels(const u32 *pix, int pitch)
{
    int x, y;
    if (!pix)
        return;
    int top = 0, bot = 0;
    for (x = 0; x < FW; x += 4) {   /* a picture up to the GBA screen's edge */
        /* opaque only: a blended picture (Surf) is not mirrored (Mike, 0.3.12) */
        top += (pix[BGFILL_DY * pitch + x] >> 24) == 0xFF;
        bot += (pix[(BGFILL_DY + PORT_GBA_H - 1 < BGFILL_H ? BGFILL_DY + PORT_GBA_H - 1 : BGFILL_H - 1) * pitch + x] >> 24) == 0xFF;
    }
    top = top * 4 >= FW * 9 / 10;
    bot = bot * 4 >= FW * 9 / 10;
    for (y = 0; y < H; y++) {
        /* above and below the GBA picture its rows mirrored: pictures
         * with a gradient go on without a seam */
        int gy = (y * 2 + 1) / 3 - BGFILL_DY;
        const u32 *r;
        if ((gy < 0 && !top) || (gy >= PORT_GBA_H && !bot)) {
            memcpy(sFillStage[y], sStageW[y], sizeof(sFillStage[y]));
            continue;
        }
        if (gy < 0)
            gy = -gy - 1;
        if (gy >= PORT_GBA_H)
            gy = 2 * PORT_GBA_H - 1 - gy;
        if (gy + BGFILL_DY >= BGFILL_H)
            gy = BGFILL_H - 1 - BGFILL_DY;
        r = pix + (gy + BGFILL_DY) * pitch;
        for (x = 0; x < W; x++) {
            int fx = (x * 2 + 1) / 3;   /* beside the GBA picture: mirrored */
            u32 c;
            if (fx < FX0)
                fx = 2 * FX0 - 1 - fx;
            else if (fx >= FX0 + PORT_GBA_W)
                fx = 2 * (FX0 + PORT_GBA_W) - 1 - fx;
            c = r[fx];
            sFillStage[y][x] = (c >> 24) == 0xFF ? c : (c >> 24) ? Mix(sStageW[y][x], c | 0xFF000000u, (int)(c >> 24))
                                                                : sStageW[y][x];
        }
    }
    sFill = 1;
}

/* more rows of the scenery below its band, each a bit lower and to the
 * side, the lowest in front: grass looks like more grass, rocks like more
 * rocks */
#define INTRO_STEP 14
/* the copies' places below the band (rows down, pixels across), each the
 * one before plus an uneven step: no staircase (Mike, 0.3.3) */
#define INTRO_COPIES 9
static const s16 sIntroOff[INTRO_COPIES][2] = {
    {0, 0}, {17, 53}, {35, -38}, {50, 121}, {69, 12}, {86, -97}, {104, 77}, {121, -151}, {140, 33},
};
extern int gPortIntroTask;   /* src/battle/anim/battle_intro.c */

/* The scenery in three layers - back (the GBA's band), middle (copies 1-3)
 * and front (copies 4-8, down to the screen's bottom). They come up from
 * below one after the other, front first, and sink away the other way
 * round, front last: the front stays longest, the back shortest; each
 * layer always lies over the cut lower edge of the one behind it
 * (Mike, 0.3.3). */
#define LAYER_DELAY 8
#define LAYER_MOVE 20
static int LayerOf(int k)
{
    return k == 0 ? 0 : k <= 3 ? 1 : 2;
}

static void IntroRows(u32 *fl, int fpitch)
{
    static u32 startFrame, exitFrame;
    static int exiting;
    int x, y, k, top = -1, bot = -1, L, shift[3], show[3];
    u32 now = Port_FrameCounter();
    for (y = 0; y < FH; y++) {
        int n = 0;
        for (x = 0; x < FW; x += 4)
            n += (sIntroPix[y * fpitch + x] >> 24) != 0;
        if (n > FW / 40) {
            if (top < 0) top = y;
            bot = y + 1;
        }
    }
    if (!sIntroOn) {
        startFrame = now;
        exiting = 0;
    }
    sIntroOn = 1;
    if (!exiting && gPortIntroTask >= 0 && gTasks[gPortIntroTask].data[0] == 3 && gTasks[gPortIntroTask].data[3] == 0) {
        exiting = 1;
        exitFrame = now;
    }
#ifndef __vita__
    if (getenv("PKR_INTRO_LOG"))
        fprintf(stderr, "[intro] %u t=%d top=%d bot=%d exit=%d st=%d d3=%d\n", now, (int)(now - startFrame), top, bot, exiting,
                gPortIntroTask >= 0 ? gTasks[gPortIntroTask].data[0] : -1, gPortIntroTask >= 0 ? gTasks[gPortIntroTask].data[3] : -1);
#endif
    if (top < 0)
        return;
    for (L = 0; L < 3; L++) {
        int minOff = sIntroOff[L == 0 ? 0 : L == 1 ? 1 : 4][0];
        int h = (H - FY) * 2 / 3 - (top + minOff) + 2;   /* down to out of sight */
        int in = (int)(now - startFrame) - (2 - L) * LAYER_DELAY;
        show[L] = in >= 0;
        shift[L] = in < 0 ? h : in < LAYER_MOVE ? h * (LAYER_MOVE - in) / LAYER_MOVE : 0;
        if (exiting) {
            int out = (int)(now - exitFrame) - L * LAYER_DELAY;
            if (out >= LAYER_MOVE)
                show[L] = 0;
            else if (out > 0)
                shift[L] = h * out / LAYER_MOVE;
        }
    }
    for (k = 0; k < INTRO_COPIES; k++) {
        int sh, dy;
        L = LayerOf(k);
        if (!show[L])
            continue;
        sh = ((sIntroOff[k][1] % FW) + FW) % FW;
        dy = sIntroOff[k][0] + shift[L];
        for (y = top; y < bot; y++) {
            int ty = y + dy;
            const u32 *sr = sIntroPix + y * fpitch;
            u32 *d;
            if (ty < 0 || ty >= FH)
                continue;
            d = fl + ty * fpitch;
            for (x = 0; x < FW; x++) {
                int sx = x - sh;
                u32 c;
                if (sx < 0) sx += FW;
                c = sr[sx];
                if (c >> 24)
                    d[x] = c;
            }
        }
    }
}

static void ObjBox(int i, int *x, int *y, int *w, int *h)
{
    extern u8 gHostOam[];
    static const u8 sz[3][4][2] = {
        {{8, 8}, {16, 16}, {32, 32}, {64, 64}},
        {{16, 8}, {32, 8}, {32, 16}, {64, 32}},
        {{8, 16}, {8, 32}, {16, 32}, {32, 64}},
    };
    u16 a0 = gHostOam[i * 8] | (gHostOam[i * 8 + 1] << 8), a1 = gHostOam[i * 8 + 2] | (gHostOam[i * 8 + 3] << 8);
    int shape = (a0 >> 14) & 3, size = (a1 >> 14) & 3;
    if ((a0 & 0x300) == 0x200 || shape == 3) {
        *x = *y = *w = *h = 0;
        return;
    }
    *w = sz[shape][size][0];
    *h = sz[shape][size][1];
    if ((a0 & 0x300) == 0x300) {
        *w *= 2;
        *h *= 2;
    }
    *y = a0 & 255;
    if (*y >= 160) *y -= 256;
    *x = a1 & 511;
    if (*x >= 240) *x -= 512;
}

/* how far the screen is faded (the game fades the palettes) */
static int FadeAmount(int *white)
{
    u16 c = gPaletteFade.blendColor;
#ifndef __vita__
    if (getenv("PKR_FADE_LOG"))
        fprintf(stderr, "[fade] f%u act%d sel%08X y%d bc%04X  bd %04X/%04X p1 %04X/%04X\n", Port_FrameCounter(), gPaletteFade.active,
                (unsigned)gPaletteFade.multipurpose1, gPaletteFade.y, c, gPlttBufferFaded[0], gPlttBufferUnfaded[0], gPlttBufferFaded[1], gPlttBufferUnfaded[1]);
#endif
    if (!(gPaletteFade.multipurpose1 & 1)) {
        /* no normal fade of the backdrop: measured from the palettes - an
         * ended fade (the selection cleared, the palettes still dark) and
         * the fast fades (battle end) darken them all alike; the stage goes
         * along, else black silhouettes on it (Mike, 0.3.12/0.3.15) */
        int i, n = 0, dark = 0, light = 0, kd = 1, kl = 1, hd[32] = {0}, hl[32] = {0};
        long su = 0, sf = 0, sw = 0;
        for (i = 1; i < 512; i++) {
            u16 u = gPlttBufferUnfaded[i], f = gPlttBufferFaded[i];
            int lu, lf;
            if ((i & 15) == 0)
                continue;
            lu = (u & 31) + ((u >> 5) & 31) + ((u >> 10) & 31);
            lf = (f & 31) + ((f >> 5) & 31) + ((f >> 10) & 31);
            if (lu < 6 || lu > 87)   /* black or white: no measure */
                continue;
            n++;
            {   /* the step of the colour (largest of its channels) */
                int ch, md = 0, ml = 0;
                for (ch = 0; ch < 15; ch += 5) {
                    int d = (int)((u >> ch) & 31) - (int)((f >> ch) & 31);
                    if (d > md) md = d;
                    if (-d > ml) ml = -d;
                }
                hd[md]++;
                hl[ml]++;
            }
            dark += lf < lu;
            light += lf > lu;
            su += lu; sf += lf; sw += 93 - lu;
        }
        if (n < 32)
            return 0;
        for (i = 1; i < 32; i++) {   /* the most common step: the fade's */
            if (hd[i] > hd[kd]) kd = i;
            if (hl[i] > hl[kl]) kl = i;
        }
        /* how far the colours went, on the 0..31 scale (the fast fades
         * step every channel by the same amount) */
#ifndef __vita__
        if (getenv("PKR_MFADE_LOG") && (dark * 10 >= n * 9 || light * 10 >= n * 9))
            fprintf(stderr, "[mfade] f%u d%d l%d n%d kd%d kl%d\n", Port_FrameCounter(), dark, light, n, kd, kl);
#endif
        if (dark * 10 >= n * 9) {
            *white = 0;
            return sf == 0 ? 256 : kd * 256 / 31;
        }
        if (light * 10 >= n * 9) {
            *white = 1;
            return sw == 0 || sf >= (long)n * 93 ? 256 : kl * 256 / 31;
        }
        return 0;
    }
    *white = (c & 31) + ((c >> 5) & 31) + ((c >> 10) & 31) > 45;
    return gPaletteFade.y * 16;
}

static u32 Rnd(u32 *s)
{
    *s = *s * 1103515245u + 12345u;
    return *s >> 8;
}

/* the weather's tint, once per battle */
static void BakeWeather(void)
{
    u32 tint = 0;
    int t = 0, x, y;
    switch (sWeather) {
    case WEATHER_RAIN_LIGHT: case WEATHER_RAIN_MED: tint = 0xFF706860u; t = 70; break;
    case WEATHER_RAIN_HEAVY: tint = 0xFF706860u; t = 110; break;
    case WEATHER_SANDSTORM: tint = 0xFF60A8D8u; t = 70; break;
    case WEATHER_ASH: tint = 0xFF808890u; t = 60; break;
    case WEATHER_FOG_1: case WEATHER_FOG_2: case WEATHER_FOG_3: tint = 0xFFE8E8E8u; t = 120; break;
    case WEATHER_DROUGHT: tint = 0xFF80E0FFu; t = 60; break;
    case WEATHER_SUNNY: tint = 0xFF80E0FFu; t = 25; break;
    }
    {
        u32 r = 0, g = 0, b = 0, n = 0;
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++) {
                u32 c = sStageW[y][x] = t ? Mix(sStage[y][x], tint, t) : sStage[y][x];
                if (y >= FY) {
                    r += c & 255; g += (c >> 8) & 255; b += (c >> 16) & 255; n++;
                }
            }
        sKey = (((b / n) & 0xF8) << 16 | ((g / n) & 0xF8) << 8 | ((r / n) & 0xF8)) | 0x070707u;
    }
}

/* moving weather (rain, sand, ash, snow): lines over the stage */
static PortParticle sPart[1024];
static int sNPart;

static void AddPart(int x0, int y0, int x1, int y1, u32 c)
{
    if (sNPart < 1024) {
        PortParticle *p = &sPart[sNPart++];
        p->x0 = (s16)x0; p->y0 = (s16)y0; p->x1 = (s16)x1; p->y1 = (s16)y1; p->color = c;
    }
}

static void Particles(void)
{
    u32 seed = 1;
    int i, n, x, y;
    sNPart = 0;
    switch (sWeather) {
    case WEATHER_RAIN_LIGHT:
    case WEATHER_RAIN_MED:
    case WEATHER_RAIN_HEAVY:
        n = sWeather == WEATHER_RAIN_HEAVY ? 260 : sWeather == WEATHER_RAIN_MED ? 160 : 90;
        for (i = 0; i < n; i++) {
            int x0 = (int)(Rnd(&seed) % (W + 80)), sp = 9 + (int)(Rnd(&seed) % 5);
            int y0 = (int)((Rnd(&seed) + sFrame * sp) % (H + 40)) - 20;
            x0 = (x0 - (int)(sFrame * sp / 3)) % (W + 80);
            if (x0 < 0) x0 += W + 80;
            AddPart(x0 - 40, y0, x0 - 43, y0 + 9, 0x8CF8E0C8u);
        }
        break;
    case WEATHER_SANDSTORM:
        for (i = 0; i < 420; i++) {
            int sp = 4 + (int)(Rnd(&seed) % 6);
            x = (int)((Rnd(&seed) + sFrame * sp) % W);
            y = (int)((Rnd(&seed) + (sFrame * sp) / 5) % H);
            AddPart(x, y, x + 1, y, 0xFF4890D0u);
        }
        break;
    case WEATHER_ASH:
    case WEATHER_SNOW:
        for (i = 0; i < 220; i++) {
            int sp = 1 + (int)(Rnd(&seed) % 2), ph = (int)(Rnd(&seed) % 64);
            u32 col = sWeather == WEATHER_ASH ? 0xFF707070u : 0xFFF8F8F8u;
            x = (int)((Rnd(&seed) + (sFrame + ph) / 3) % W);
            y = (int)((Rnd(&seed) + sFrame * sp / 2) % H);
            x = (x + ((((sFrame + ph) >> 4) & 1) ? 1 : 0)) % W;
            AddPart(x, y, x + 1, y + 1, col);
        }
        break;
    }
}

/* ---- the frame -------------------------------------------------------- */

static PortBlit sBlit[VIRTUAPPU_MODE1_MAX_REGIONS], sHudBlit[128];
static u32 sHud[PORT_GBA_H][PORT_GBA_W];

/* The battle windows sit in a dark grey band on the GBA (the bottom of the
 * screen); copied alone they would carry it as an extra frame. Pixels of
 * the band's colour that reach the window's edge become transparent, so
 * the boxes stand free like the field message box (Mike's wish, 0.2.9). */
static void Unframe(u32 *ui, int pitch, const virtuappu_mode1_region *g)
{
    static u16 stack[PORT_GBA_W * PORT_GBA_H];
    static u8 seen[PORT_GBA_H][PORT_GBA_W];
    int x0 = g->x0 - g->dx, y0 = g->y0 - g->dy, w = g->x1 - g->x0, h = g->y1 - g->y0;
    int x, y, n = 0, k, best = 0;
    u32 band = 0, cand[4];
    if (x0 < 0 || y0 < 0 || x0 + w > PORT_GBA_W || y0 + h > PORT_GBA_H || w < 8 || h < 8)
        return;
    /* the band colour: the corners agree on it */
    cand[0] = ui[y0 * pitch + x0];
    cand[1] = ui[y0 * pitch + x0 + w - 1];
    cand[2] = ui[(y0 + h - 1) * pitch + x0];
    cand[3] = ui[(y0 + h - 1) * pitch + x0 + w - 1];
    for (k = 0; k < 4; k++) {
        int m = 0, j;
        for (j = 0; j < 4; j++)
            m += cand[j] == cand[k];
        if (m > best) { best = m; band = cand[k]; }
    }
    if (best < 3 || !(band >> 24))
        return;
    {   /* only a dark band (not a white box edge) */
        int r = band & 255, gg = (band >> 8) & 255, b = (band >> 16) & 255;
        if (r + gg + b > 3 * 128)
            return;
    }
    for (y = y0; y < y0 + h; y++)
        memset(&seen[y][x0], 0, (size_t)w);
#define PUSH(px, py) do { if (!seen[py][px] && ui[(py) * pitch + (px)] == band) { seen[py][px] = 1; stack[n++] = (u16)((py) * PORT_GBA_W + (px)); } } while (0)
    for (x = x0; x < x0 + w; x++) {
        PUSH(x, y0);
        PUSH(x, y0 + h - 1);
    }
    for (y = y0; y < y0 + h; y++) {
        PUSH(x0, y);
        PUSH(x0 + w - 1, y);
    }
    while (n > 0) {
        int p = stack[--n], px = p % PORT_GBA_W, py = p / PORT_GBA_W;
        ui[py * pitch + px] &= 0x00FFFFFFu;
        if (px > x0) PUSH(px - 1, py);
        if (px < x0 + w - 1) PUSH(px + 1, py);
        if (py > y0) PUSH(px, py - 1);
        if (py < y0 + h - 1) PUSH(px, py + 1);
    }
#undef PUSH
}

/* After both passes: the frame for the platform. */
/* shadows under the battlers' sprites (Pokemon, or the trainer while it is
 * on the field): where the figure is across, on its side's ground line */
static PortShadow sShadow[4];
static int IsTrainerPic(const struct Sprite *sp);
extern const union AnimCmd *const gSpriteAnimTable_81E7C64[];
extern u8 gBattlerSpriteIds[], gBattlersCount;
u8 GetBattlerSpriteCoord(u8, u8);
u8 GetBattlerSide(u8);
static int Shadows(void)
{
    int b, n = 0;
    if (gPortDexPage || gMain.callback2 != BattleMainCB2)
        return 0;
    for (b = 0; b < gBattlersCount && b < 4; b++) {
        u8 id = gBattlerSpriteIds[b];
        const struct Sprite *sp;
        int foe = GetBattlerSide(b) == 1, gy;
        if (id >= MAX_SPRITES)
            continue;
        sp = &gSprites[id];
        /* only the battler's own picture (a Pokemon or its trainer) - the
         * id can point at a reused slot (a move's particle) after a faint;
         * not while it grows from / shrinks into the ball */
        if (!sp->inUse || sp->invisible || (sp->oam.affineMode && gOamMatrices[sp->oam.matrixNum].a < 0xE0) ||
            (sp->anims != gSpriteAnimTable_81E7C64 && !IsTrainerPic(sp)))
            continue;
        gy = GetBattlerSpriteCoord(b, 1) + (foe ? 34 : 30);
        /* the place, not a move's shaking or lunging: only the slides in
         * and out (big offsets) move the shadow (Mike, 0.3.15) */
        sShadow[n].cx = (int16_t)SX(sp->x + (sp->x2 >= 40 || sp->x2 <= -40 ? sp->x2 : 0));
        sShadow[n].cy = (int16_t)SY(gy);
        sShadow[n].rx = foe ? 50 : 70;
        sShadow[n].ry = foe ? 12 : 14;
        n++;
    }
#ifndef __vita__
    if (getenv("PKR_SHADOW_LOG"))
        for (b = 0; b < n; b++) fprintf(stderr, "[shadow] f%u %d,%d\n", Port_FrameCounter(), sShadow[b].cx, sShadow[b].cy);
#endif
    return n;
}

/* trainers' pictures keep their pixels (no Scale3x on faces: Mike, 0.3.14):
 * their opaque pixels in the field get alpha 0xFE, the shader leaves those */
extern const union AnimCmd *const *const gUnknown_081EC2A4[], *const *const gUnknown_081ECACC[];
static int IsTrainerPic(const struct Sprite *sp)
{
    int i;
    for (i = 0; i < 3; i++)
        if (sp->anims == gUnknown_081ECACC[i])
            return 1;
    for (i = 0; i < 94; i++)
        if (sp->anims == gUnknown_081EC2A4[i])
            return 1;
    return 0;
}

static int gMarked;
static void MarkTrainers(u32 *fl, int fpitch)
{
    extern u8 gHostVram[];
    int i, x, y;
    for (i = 0; i < MAX_SPRITES; i++) {
        const struct Sprite *sp = &gSprites[i];
        int x0, y0;
        if (!sp->inUse || sp->invisible || !IsTrainerPic(sp))
            continue;
        x0 = sp->x + sp->x2 + sp->centerToCornerVecX + FX0;
        y0 = sp->y + sp->y2 + sp->centerToCornerVecY;
        for (y = 0; y < 64; y++)
            for (x = 0; x < 64; x++) {
                int fx = x0 + x, fy = y0 + y, tx = !sp->oam.affineMode && (sp->oam.matrixNum & 8) ? 63 - x : x, t, b;
                if (fx < 0 || fy < 0 || fx >= FW || fy >= 112)
                    continue;
                t = sp->oam.tileNum + (y / 8) * 8 + tx / 8;
                b = gHostVram[0x10000 + (t & 1023) * 32 + (y & 7) * 4 + (tx & 7) / 2];
                if (((tx & 1) ? b >> 4 : b & 15) && (fl[fy * fpitch + fx] >> 24) == 0xFF)
                    fl[fy * fpitch + fx] &= 0xFEFFFFFFu, gMarked++;
            }
    }
}

void PortStage_Present(const u32 *field, int fpitch, const u32 *ui, int upitch)
{
    static unsigned serial;
    static int lastState;
    PortBattleFrame f;
    int i, x, y, white = 0, fade = FadeAmount(&white), nblit = 0, nhud = 0;

    if (sState != lastState || sFrame == 1)
        serial++;
    lastState = sState;
    Particles();
    for (i = 0; i < sRegCount; i++)
        Unframe((u32 *)ui, upitch, &sReg[i]);
    /* a window over our healthbox (the switch question's Yes/No): the
     * window's region is a little wider than its frame, and the box's
     * pixels there would come along as a thin column (Mike, 0.3.3) */
    if (sHudPix)
        for (i = 0; i < sRegCount; i++) {
            const virtuappu_mode1_region *g = &sReg[i];
            int x0 = g->x0 - g->dx, y0 = g->y0 - g->dy, w = g->x1 - g->x0, h = g->y1 - g->y0;
            u32 *u = (u32 *)ui;
            for (y = y0; y < y0 + h; y++)
                for (x = x0; x < x0 + w; x++) {
                    int p = y * upitch + x;
                    if (x < 0 || y < 0 || x >= PORT_GBA_W || y >= PORT_GBA_H)
                        continue;
                    if (x > x0 + 2 && x < x0 + w - 3 && y > y0 + 2 && y < y0 + h - 3)
                        continue;   /* the rim only */
                    if ((sHudPix[p] >> 24) && u[p] == sHudPix[p])
                        u[p] &= 0x00FFFFFFu;
                }
        }
    for (i = 0; i < sRegCount; i++) {
        const virtuappu_mode1_region *g = &sReg[i];
        PortBlit *b = &sBlit[nblit++];
        b->sx = (s16)(g->x0 - g->dx); b->sy = (s16)(g->y0 - g->dy);
        b->w = (s16)(g->x1 - g->x0); b->h = (s16)(g->y1 - g->y0);
        b->dx = (s16)g->x0; b->dy = (s16)g->y0;
    }
    /* healthboxes: their own picture without the window pixels under them */
    for (i = 0; i < 128; i++) {
        int ox, oy, ow, oh, x0, y0, x1, y1;
        if (!sUiObj[i])
            continue;
        ObjBox(i, &ox, &oy, &ow, &oh);
        x0 = ox < 0 ? 0 : ox; y0 = oy < 0 ? 0 : oy;
        x1 = ox + ow > PORT_GBA_W ? PORT_GBA_W : ox + ow; y1 = oy + oh > PORT_GBA_H ? PORT_GBA_H : oy + oh;
        if (x0 >= x1 || y0 >= y1)
            continue;
        if (IsHud(i)) {
            for (y = y0; y < y1; y++)
                for (x = x0; x < x1; x++)
                    sHud[y][x] = !PortView_InWindow(x, y) ? ui[y * upitch + x]
                                 : sHudPix ? sHudPix[y * upitch + x] : 0;
            sHudBlit[nhud].sx = (s16)x0; sHudBlit[nhud].sy = (s16)y0;
            sHudBlit[nhud].w = (s16)(x1 - x0); sHudBlit[nhud].h = (s16)(y1 - y0);
            sHudBlit[nhud].dx = (s16)(x0 + sUiDx[i]); sHudBlit[nhud].dy = (s16)(y0 + sUiDy[i]);
            nhud++;
        } else if (nblit < VIRTUAPPU_MODE1_MAX_REGIONS) {   /* a sprite on a window */
            PortBlit *b = &sBlit[nblit++];
            b->sx = (s16)x0; b->sy = (s16)y0; b->w = (s16)(x1 - x0); b->h = (s16)(y1 - y0);
            b->dx = (s16)(x0 + sUiDx[i]); b->dy = (s16)(y0 + sUiDy[i]);
        }
    }
    memset(&f, 0, sizeof(f));
    f.stage = sFill ? &sFillStage[0][0] : &sStageW[0][0];
    {
        static int lastFill;
        if (sFill || lastFill)
            serial++;
        lastFill = sFill;
    }
    f.stageSerial = serial;
    f.parts = sPart;
    f.nparts = sNPart;
    f.shadows = sShadow;
    f.nshadows = Shadows();
    f.fadeColor = white ? 0xFFFFFFFFu : 0xFF000000u;
    f.fade = fade > 255 ? 255 : fade;
    {   /* the GBA screen blanked (the battle being set up): all of it black,
         * not a black box on the stage (Mike, 0.3.14) */
        extern u8 gHostIo[];
        if (gHostIo[0] & 0x80) {
            f.fadeColor = 0xFF000000u;
            f.fade = 255;
        }
    }
    if (!gPortDexPage) {   /* the GBA hides everything under its text band: so do we
                            * (else e.g. the lower rows of a back sprite flicker
                            * below the boxes when it moves - Mike's grey bar) */
        u32 *fl = (u32 *)field;
        for (y = 112; y < FH; y++)
            for (x = 0; x < FW; x++)
                fl[y * fpitch + x] &= 0x00FFFFFFu;
        if (sIntroPix)
            IntroRows(fl, fpitch);
        gMarked = 0;
        MarkTrainers(fl, fpitch);
#ifndef __vita__
        if (getenv("PKR_MARK_LOG") && Port_FrameCounter() % 50 == 0)
            fprintf(stderr, "[mark] f%u %d\n", Port_FrameCounter(), gMarked);
#endif
#ifndef __vita__
        if (sIntroPix && getenv("PKR_INTRO_DUMPI") && Port_FrameCounter() == (u32)atoi(getenv("PKR_INTRO_DUMPI"))) {
            FILE *o = fopen("/tmp/w13/in.ppm", "wb");
            fprintf(o, "P6 %d %d 255\n", FW, FH);
            for (y = 0; y < FH; y++)
                for (x = 0; x < FW; x++) {
                    u32 c = sIntroPix[y * fpitch + x];
                    if (!(c >> 24)) c = 0xFFFF00FF;
                    fputc(c & 255, o); fputc((c >> 8) & 255, o); fputc((c >> 16) & 255, o);
                }
            fclose(o);
        }
        if (sIntroPix && getenv("PKR_INTRO_DUMP") && Port_FrameCounter() == (u32)atoi(getenv("PKR_INTRO_DUMP"))) {
            FILE *o = fopen("/tmp/w13/fl.ppm", "wb");
            fprintf(o, "P6 %d %d 255\n", FW, FH);
            for (y = 0; y < FH; y++)
                for (x = 0; x < FW; x++) {
                    u32 c = fl[y * fpitch + x];
                    if (!(c >> 24)) c = 0xFFFF00FF;
                    fputc(c & 255, o); fputc((c >> 8) & 255, o); fputc((c >> 16) & 255, o);
                }
            fclose(o);
        }
#endif
    }
#ifndef __vita__
    if (getenv("PKR_FIELD_DUMP") && Port_FrameCounter() == (u32)atoi(getenv("PKR_FIELD_DUMP"))) {
        int xs[6] = {5, 30, 60, 160, 290, 315};
        for (i = 0; i < 6; i++)
            fprintf(stderr, "[field] x%d y40 %08X y100 %08X\n", xs[i], field[40 * fpitch + xs[i]], field[100 * fpitch + xs[i]]);
    }
#endif
    f.field = field;
    f.fieldPitch = fpitch;
    f.fieldW = FW;
    f.fieldH = FH;
    /* the dex page of a caught Pokemon: the whole GBA picture on the stage */
    f.fieldY = gPortDexPage ? (H - FH * 3 / 2) / 2 : FY;
    f.ui = ui;
    f.uiPitch = upitch;
    f.blits = sBlit;
    f.nblits = nblit;
    f.hud = &sHud[0][0];
    f.hudBlits = sHudBlit;
    f.nhud = nhud;
#ifndef __vita__
    if (getenv("PKR_NOUI"))   /* host: battle field without boxes/text (LiveArea pictures) */
        f.nblits = f.nhud = 0;
#endif
    Platform_PresentBattle(&f);
}

/* ---- the frame in software (host, and the Vita without GPU path) ------- */

static inline u32 Avg(u32 a, u32 b)
{
    if (!(a >> 24))
        return b;
    if (!(b >> 24))
        return a;
    return ((((a >> 24) + (b >> 24)) >> 1) << 24) | (((a & 0xFEFEFEu) >> 1) + ((b & 0xFEFEFEu) >> 1));
}

/* source pixels of an output pixel at 1.5x: a, between a and b, b */
static void Taps(int o, int *s0, int *s1)
{
    int k = (o / 3) * 2;
    switch (o % 3) {
    case 0: *s0 = *s1 = k; break;
    case 1: *s0 = k; *s1 = k + 1; break;
    default: *s0 = *s1 = k + 1; break;
    }
}

static void CpuBlit(u32 *fb, int pitch, const u32 *src, int spitch, const PortBlit *b)
{
    int x, y;
    for (y = 0; y < b->h; y++) {
        int sy = b->sy + y, dy = b->dy + y;
        if (sy < 0 || sy >= PORT_GBA_H || dy < 0 || dy >= H)
            continue;
        for (x = 0; x < b->w; x++) {
            int sx = b->sx + x, dx = b->dx + x;
            u32 c;
            if (sx < 0 || sx >= PORT_GBA_W || dx < 0 || dx >= W)
                continue;
            c = src[sy * spitch + sx];
            if (c >> 24)
                fb[dy * pitch + dx] = c;
        }
    }
}

static void CpuShadow(u32 *fb, int pitch, const PortShadow *s)
{
    int x, y;
    for (y = -s->ry; y <= s->ry; y++)
        for (x = -s->rx; x <= s->rx; x++) {
            float d = (float)(x * x) / (s->rx * s->rx) + (float)(y * y) / (s->ry * s->ry);
            int yy = s->cy + y, xx = s->cx + x;
            if (d >= 1.0f || yy < 0 || yy >= H || xx < 0 || xx >= W)
                continue;
            fb[yy * pitch + xx] = Mix(fb[yy * pitch + xx], 0xFF102010u, (int)(110 * (1.0f - d)));
        }
}

static void CpuLine(u32 *fb, int pitch, const PortParticle *p)
{
    int n = abs(p->x1 - p->x0) > abs(p->y1 - p->y0) ? abs(p->x1 - p->x0) : abs(p->y1 - p->y0), k;
    int a = (int)(p->color >> 24);
    for (k = 0; k <= n; k++) {
        int x = n ? p->x0 + (p->x1 - p->x0) * k / n : p->x0, y = n ? p->y0 + (p->y1 - p->y0) * k / n : p->y0;
        if (x >= 0 && x < W && y >= 0 && y < H)
            fb[y * pitch + x] = a >= 255 ? p->color : Mix(fb[y * pitch + x], p->color | 0xFF000000u, a);
    }
}

void PortStage_ComposeCpu(const PortBattleFrame *f, u32 *fb, int pitch)
{
    static u32 row[FH][W];
    static short tx0[W], tx1[W];
    static int init;
    int x, y, i;

    if (!init) {
        int a, b;
        for (x = 0; x < W; x++) {
            Taps(x, &a, &b);
            tx0[x] = (short)a;
            tx1[x] = (short)b;
        }
        init = 1;
    }
    for (y = 0; y < H; y++)
        memcpy(fb + y * pitch, f->stage + y * W, W * 4);
    for (i = 0; i < f->nshadows; i++)
        CpuShadow(fb, pitch, &f->shadows[i]);
    for (i = 0; i < f->nparts; i++)
        CpuLine(fb, pitch, &f->parts[i]);
    if (f->fade > 0)
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++)
                fb[y * pitch + x] = Mix(fb[y * pitch + x], f->fadeColor, f->fade);
    /* field rows scaled across, then down */
    for (y = 0; y < f->fieldH && y * 3 / 2 + f->fieldY < H; y++) {
        const u32 *s = f->field + y * f->fieldPitch;
        for (x = 0; x < W; x++) {
            u32 a = s[tx0[x]];
            if (tx1[x] != tx0[x])
                a = Avg(a, s[tx1[x]]);
            row[y][x] = a;
        }
    }
    for (y = f->fieldY; y < H; y++) {
        int a, b;
        u32 *p = fb + y * pitch;
        Taps(y - f->fieldY, &a, &b);
        if (b >= f->fieldH)
            break;
        for (x = 0; x < W; x++) {
            u32 c = a == b ? row[a][x] : Avg(row[a][x], row[b][x]);
            if ((c >> 24) >= 0xFE)
                p[x] = c | 0xFF000000u;
            else if (c >> 24)   /* blended over the stage (Surf) */
                p[x] = Mix(p[x], c | 0xFF000000u, (int)(c >> 24));
        }
    }
    for (i = 0; i < f->nblits; i++)
        CpuBlit(fb, pitch, f->ui, f->uiPitch, &f->blits[i]);
    for (i = 0; i < f->nhud; i++)
        CpuBlit(fb, pitch, f->hud, PORT_GBA_W, &f->hudBlits[i]);
}
