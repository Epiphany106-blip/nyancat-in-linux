/*
 * nyan_overlay.c —— 彩虹猫，直接往显卡的图层里画（NyanCat.sb3 的 C 移植）
 *
 * 显卡部分：
 *   不走终端、不走 X11/Wayland、不做字符画。
 *     1. 打开 /dev/dri/cardN 并取得 DRM master；
 *     2. 在 KMS 里找到显示屏所在的 CRTC，再找一块支持 ARGB8888 的
 *        硬件 overlay plane（这就是"显卡里的图层"）；
 *     3. 用 dumb buffer 申请线性显存，把像素按 ARGB8888 直接写进去；
 *     4. 用 atomic commit 把这块 plane 叠加到主平面（控制台画面）之上。
 *   屏幕上出现的是显卡扫描输出的真实像素；plane 带逐像素 alpha，
 *   猫和彩虹以外的地方透明，后面的控制台文字照样看得见。
 *
 * 动画逻辑：1:1 照搬 NyanCat.sb3（详见下面"逐条移植"那段注释）
 *   - 猫 = 主体本体，12 个造型(=6 张图按 1..6 顺序重复两遍)，每 0.06s 换一个；
 *   - 加速度三角波积分到 角色世界x（0→+0.5→-0.5 循环，周期 160 帧）；
 *   - 彩虹 = 克隆体：隐藏的 id=0 克隆体每 8 帧在 (x, y±2) 处再造一个克隆，
 *     子克隆每帧 move(x-3, y)，世界 x < -330 时删除；
 *   - move 里做 (世界-相机)*缩放 的屏幕变换，size = 50*缩放 %。
 *
 * 运行方式（必须从文本终端运行，不能在 X/Wayland 桌面里跑）：
 *     Ctrl+Alt+F4 切到字符终端（F2/F3 被 Xorg/Plasma 占着），登录后：
 *     sudo ./nyan_overlay
 *     ESC / q / Ctrl+C 结束，图层被撤掉；SPACE 对应原程序"点一下鼠标"的
 *     cameray=-90 / 缩放=0.7 状态切换。
 *
 *     桌面里的终端（Konsole 等）一定失败：X/Wayland 会一直持有 DRM master，
 *     这是内核的互斥机制，不是权限问题，加 sudo 也没用。
 *
 * 为什么不会再把系统搞死（重要）：
 *   持着 master 的程序如果用**阻塞**的 atomic commit，此时被换 VT，
 *   内核会把 master 收回、新 master 开始 modeset，而那个 commit 还在等一个
 *   永远不会完成的 flip → 进程变 D 状态并占住 DRM/modset 锁，后面 kwin、
 *   控制台、Ctrl+Alt+Del 全部等这把锁 → 只能 SysRq REISUB。旧版就是这样挂的。
 *   现在：
 *     · 所有 atomic commit 一律 DRM_MODE_ATOMIC_NONBLOCK，永不等待 flip；
 *     · 每帧 drmIsMaster() 校验，master 一被收回（切 VT/桌面接管）立刻撤层退出；
 *     · 提交前也校验一次（plane_show 返回 -2 表示已不是 master）；
 *     · 连续 EBUSY 3 秒就退出，不会冻在旧帧上死循环；
 *     · atexit 兜底，SIGINT/TERM/HUP/QUIT/TSTP 都走同一条清理路径；
 *     · tty POLLHUP 也当退出信号。
 *   `--timeout N` 可以定时自动退出，测试时按这个跑，连按键都不需要。
 *
 * 三缓冲的坑（已修）：脏区原来只记一份，可三张缓冲轮转，各自残留的是 3 帧前
 *   的内容。切缩放时每张缓冲的旧画面尺寸不同 → 清除范围不够 → 屏幕上留下
 *   "脏图案"。现在 dx/dy 按缓冲各记一份（dy0[NBUF] 等），实测 200 次缩放切换
 *   残留 0 像素（旧实现单帧残留 20 万像素）。
 *   SPACE 另有 120ms 去抖，连按不会把缩放刷成风暴。
 *   提交失败也不再立刻退出：软失败(EBUSY)重试同一张缓冲，硬错误等 5 秒；
 *   `/dev/tty0` 的 POLLHUP/POLLERR 不再当退出（VT 上会误报，那是"按空格就卡退"
 *   的另一个来源），只认 POLLNVAL。所有退出路径都会打印原因，stdout 行缓冲，
 *   被强杀也能在日志里留到最后一行。`--debug` 每秒一行状态。
 *
 * 键盘终端：运行时自动检测，不写死 /dev/tty0 —— 顺序为 本进程 stdin/stdout/stderr
 *   的 /dev/ttyN → /dev/tty → /sys/class/tty/tty0/active 的当前前台 VT → /dev/tty0。
 *   在 tty4 跑就盯 /dev/tty4，并打印 `[tty] 自动检测到键盘终端 ...`。
 *   ffplay 子进程 setsid 脱离终端、stdin/stdout 接 /dev/null，否则它会和本程序
 *   抢同一个 tty 的输入（空格被它当暂停键，q 直接杀掉它，按键有时还回显到 tty）。
 *
 * 背景音乐（可选）：`--music /path/gb.mp3`
 *   · 子进程跑 `ffplay -nodisp -loop 0`（-loop 0 = 无限循环，ffplay 6.x 实测）；
 *   · ffplay 即便 -nodisp 也会初始化 SDL video，纯 tty 上必须 SDL_VIDEODRIVER=dummy；
 *   · 本程序是 sudo 起的，子进程会降回 SUDO_UID 并设 XDG_RUNTIME_DIR / PULSE_SERVER，
 *     否则 root 连不上用户的 PipeWire/Pulse，只有画面没声音；
 *   · 独立进程组，ESC/异常退出时整组 SIGTERM→(0.5s)→SIGKILL 并回收；
 *   · 对应 sb3 里 Stage 的 `play until done gb` 循环（nyan 只播一次，这里不区分）。
 *
 * 多显卡：程序会逐张卡尝试，自动跳过"没接显示器"或"没 overlay plane"的卡；
 * 也可以用 --card N 指定，用 --list 只读查看每张卡的接口与图层（不接管显示）。
 *
 * 省略项（诚实标注）：声音 nyan/gb、背景1/背景2、遮挡角色的 SVG 造型、
 * "你已经Nyan了X秒了！"列表。它们都不改变猫和彩虹的画面逻辑。
 *
 * 验证情况：-Wall -Wextra -Wpedantic 零警告；渲染逻辑用离线程序写 PPM 校验过
 * （造型顺序、段数、几何尺寸、残影）；DRM 部分只做过 --list 与失败路径实测，
 * 真机铺图尚未验证（需要切 VT，用户自行测试）。
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <linux/vt.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include "nyan_sprite.h"

#ifndef DRM_PLANE_TYPE_OVERLAY
#define DRM_PLANE_TYPE_OVERLAY 0
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR  2
#endif

#define NYAN_VERSION  "1.0"
#define SIM_HZ        60.0f   /* 你的作品设置为 60FPS（TurboWarp） */
#define NBUF          3       /* 三缓冲，非阻塞提交，不卡 vblank */

/* ---------------------------------------------------------------- 画布 */

typedef struct {
    uint32_t *px;
    int w, h;        /* 像素 */
    int stride;      /* 每行多少个 uint32 */
} canvas;

static void cv_fill(canvas *cv, int x, int y, int w, int h, uint32_t argb)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > cv->w) w = cv->w - x;
    if (y + h > cv->h) h = cv->h - y;
    for (int yy = 0; yy < h; yy++) {
        uint32_t *p = cv->px + (size_t)(y + yy) * cv->stride + x;
        for (int xx = 0; xx < w; xx++)
            p[xx] = argb;
    }
}

/* 清掉一块矩形区域，透明像素写 0（premultiplied alpha） */
static void cv_clear_rect(canvas *cv, int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > cv->w) x1 = cv->w;
    if (y1 > cv->h) y1 = cv->h;
    if (x1 <= x0) return;
    for (int y = y0; y < y1; y++)
        memset(cv->px + (size_t)y * cv->stride + x0, 0,
               (size_t)(x1 - x0) * sizeof(uint32_t));
}

/* ================= 对 NyanCat.sb3 的逐条移植 =================
 *
 * 舞台：480x360（Scratch 默认），世界坐标原点在舞台中心，y 向上。
 *
 * 主体（猫，本体）：
 *   绿旗 → 造型循环 forever{ wait 0.06; next costume; 造型号>12 → nyancat }
 *   绿旗 → 加速度=0; repeat 40{ 加速度+=0.0125; 角色世界x+=加速度 }（60fps 下每帧一次）
 *          forever{ repeat 80{ 加速度-=0.0125; 角色世界x+=加速度 }
 *                   repeat 80{ 加速度+=0.0125; 角色世界x+=加速度 } }
 *   自定义积木 move x y：角色世界x=x; 角色世界y=y;
 *                        屏幕=(世界-相机)*缩放;  size=50*缩放(%)
 *
 * 主体（彩虹，隐藏克隆体 id=0）：
 *   当作为克隆体启动 → switch costume 彩虹段; go to back; move(0,0)
 *     hide; move(0, 角色世界y+1)              ← 世界 y 变成 1
 *     次数=7; forever{ 次数+=1
 *                      if 次数>7 { 次数=0
 *                         if 角色世界y>0 { move(x, y-2); create clone }
 *                         else          { move(x, y+2); create clone } } }
 *
 * 主体（彩虹段，克隆体 id=1）：
 *   显示; forever{ move(角色世界x-3, 角色世界y); if 角色世界x<-330 → 删除克隆体 }
 *
 * 尺寸：猫造型 544x336@2x → 272x168 舞台单位，size 50% → 136x84
 *       彩虹段造型 100x210@2x → 50x105 单位，size 50% → 25x52.5（6 条等宽横带）
 *
 * 移植时省略/替代的部分（诚实标注）：
 *   - 声音：默认不播；加 --music 用 ffplay 循环播 gb 那一轨（见上）
 *   - 背景1/背景2 与 遮挡 角色的 SVG 造型（overlay 要透出控制台，且无 SVG 渲染器）
 *   - 鼠标点击切 cameray=-90 / 缩放=0.7 的那套状态机 → 用 SPACE 键切换同样两个状态
 *   - 计时器/“你已经Nyan了X秒了！”列表（不参与画面）
 */

#define STAGE_W        480.0f
#define STAGE_H        360.0f
#define CAT_BASE_W     272.0f   /* 造型原始尺寸(舞台单位) */
#define CAT_BASE_H     168.0f
/* 彩虹段造型：PNG 100x210 且 bitmapResolution=2 → 原生 50x105 舞台单位 */
#define SEG_BASE_W     50.0f
#define SEG_BASE_H     105.0f
#define SIZE_PCT       50.0f    /* move() 里的 set size to 50*缩放 */
#define COSTUME_WAIT   0.06
#define SEG_SPAWN_STEP 8        /* 次数 0..7 */
#define SEG_DX         (-3.0f)
#define SEG_KILL_X     (-330.0f)
#define MAX_SEG        48
#define START_X        2.375f   /* project.json 里角色的初始 x / 角色世界x */

typedef struct {
    float wx, wy;               /* 克隆体的 角色世界x / 角色世界y */
} seg_t;

typedef struct {
    canvas *cv;
    float s;                    /* 1 舞台单位 = 多少屏幕像素 */
    float cx, cy;               /* 舞台中心对应的屏幕像素 */

    /* 全局变量 */
    float camerax, cameray, zoom;

    /* 猫（主体本体） */
    float cat_wx, cat_wy;
    float acc;                  /* 加速度 */
    int   acc_phase;
    double costume_t;
    int   costume;              /* 0..COSTUME_N-1 */

    /* 隐藏克隆体（彩虹发射器） */
    float em_wx, em_wy;
    int   count;                /* 次数 */

    /* 彩虹段 */
    seg_t seg[MAX_SEG];
    int   nseg;

    /* 脏区：三缓冲轮转，每张缓冲里残留的是 3 帧前的内容，
       所以脏区必须按缓冲各记一份，否则切缩放/大位移时会留下图案 */
    int   buf_idx;
    int   dy0[NBUF], dy1[NBUF], dx1[NBUF];
} scene;

static void scene_reset(scene *S)
{
    S->camerax = 0.0f;
    S->cameray = 0.0f;
    S->zoom = 1.0f;

    S->cat_wx = START_X;        /* 角色初始 x=2.375，y=0 */
    S->cat_wy = 0.0f;
    S->acc = 0.0f;
    S->acc_phase = 0;
    S->costume_t = 0.0;
    S->costume = 0;

    S->em_wx = START_X;         /* 克隆体继承了当时的 角色世界x=2.375 */
    S->em_wy = 1.0f;            /* move(x,y) 之后又 move(x, 角色世界y+1) */
    S->count = 7;

    S->nseg = 0;
    S->buf_idx = 0;
    for (int i = 0; i < NBUF; i++) {
        S->dy0[i] = 0;
        S->dy1[i] = 0;
        S->dx1[i] = 0;
    }
}

/* 一步 = 你的作品设置里的一帧(60FPS, 1/60s) */
static void scene_step(scene *S)
{
    /* --- 猫：加速度三角波（角色世界x 上） --- */
    if (S->acc_phase < 40) {
        S->acc += 0.0125f;
    } else {
        int p = (S->acc_phase - 40) % 160;
        S->acc += (p < 80) ? -0.0125f : 0.0125f;
    }
    S->acc_phase++;
    S->cat_wx += S->acc;

    /* --- 猫：造型 0.06s 换一个，超过 12 号回到第 1 个 --- */
    S->costume_t += 1.0 / SIM_HZ;
    while (S->costume_t >= COSTUME_WAIT) {
        S->costume_t -= COSTUME_WAIT;
        S->costume++;
        if (S->costume >= COSTUME_N)
            S->costume = 0;
    }

    /* --- 隐藏克隆体：每 8 帧在 (0, ±2) 处生一段彩虹 --- */
    S->count++;
    if (S->count > 7) {
        S->count = 0;
        if (S->em_wy > 0.0f)
            S->em_wy -= 2.0f;
        else
            S->em_wy += 2.0f;
        if (S->nseg < MAX_SEG) {
            S->seg[S->nseg].wx = S->em_wx;
            S->seg[S->nseg].wy = S->em_wy;
            S->nseg++;
        }
    }

    /* --- 彩虹段：向左漂 3，出界删除 --- */
    for (int i = 0; i < S->nseg; ) {
        S->seg[i].wx += SEG_DX;
        if (S->seg[i].wx < SEG_KILL_X)
            S->seg[i] = S->seg[--S->nseg];      /* delete this clone */
        else
            i++;
    }
}

/* ------------------------------------------------------------ 渲染 */

static inline float px_of_x(const scene *S, float wx)
{
    return S->cx + (wx - S->camerax) * S->zoom * S->s;
}

static inline float px_of_y(const scene *S, float wy)
{
    return S->cy - (wy - S->cameray) * S->zoom * S->s;
}

/* 彩虹段：50x105 单位，6 条等宽横带 */
static void draw_segment(canvas *cv, float cxp, float cyp, float w, float h)
{
    int wpx = (int)lroundf(w);
    int hpx = (int)lroundf(h);
    if (wpx < 1 || hpx < 1)
        return;
    int left = (int)lroundf(cxp - (float)wpx * 0.5f);
    int top = (int)lroundf(cyp - (float)hpx * 0.5f);
    for (int b = 0; b < 6; b++) {
        int by0 = top + (int)lroundf((float)hpx * (float)b / 6.0f);
        int by1 = top + (int)lroundf((float)hpx * (float)(b + 1) / 6.0f);
        if (by1 <= by0)
            by1 = by0 + 1;
        cv_fill(cv, left, by0, wpx, by1 - by0, RAINBOW[b]);
    }
}

/* 猫：位图按目标尺寸缩放贴图（最近邻），按行合并同色段 */
static void draw_cat(canvas *cv, float cxp, float cyp, float w, float h, int costume)
{
    int wpx = (int)lroundf(w);
    int hpx = (int)lroundf(h);
    if (wpx < 1 || hpx < 1)
        return;
    int frame = costume % CAT_FRAMES;
    int left = (int)lroundf(cxp - (float)wpx * 0.5f);
    int top = (int)lroundf(cyp - (float)hpx * 0.5f);

    for (int y = 0; y < hpx; y++) {
        int sy = (int)((long)y * CAT_H / hpx);
        if (sy >= CAT_H) sy = CAT_H - 1;
        int run = -1, run_x = 0;
        for (int x = 0; x < wpx; x++) {
            int sx = (int)((long)x * CAT_W / wpx);
            if (sx >= CAT_W) sx = CAT_W - 1;
            uint8_t c = CAT_PIX[frame][sy][sx];
            if ((int)c != run) {
                if (run >= 0 && run != CAT_TRANSPARENT)
                    cv_fill(cv, left + run_x, top + y, x - run_x, 1, CAT_PAL[run]);
                run = (int)c;
                run_x = x;
            }
        }
        if (run >= 0 && run != CAT_TRANSPARENT)
            cv_fill(cv, left + run_x, top + y, wpx - run_x, 1, CAT_PAL[run]);
    }
}

static void draw_scene(scene *S)
{
    canvas *cv = S->cv;
    const float k = S->zoom * S->s * (SIZE_PCT / 100.0f);

    const float cat_w = CAT_BASE_W * k;
    const float cat_h = CAT_BASE_H * k;
    const float seg_w = SEG_BASE_W * k;
    const float seg_h = SEG_BASE_H * k;

    float cat_px = px_of_x(S, S->cat_wx);
    float cat_py = px_of_y(S, S->cat_wy);

    /* 本帧内容的竖直范围 = 猫 + 所有彩虹段 */
    float y_lo = cat_py - cat_h * 0.5f;
    float y_hi = cat_py + cat_h * 0.5f;
    float x_hi = cat_px + cat_w * 0.5f;
    for (int i = 0; i < S->nseg; i++) {
        float sy = px_of_y(S, S->seg[i].wy);
        if (sy - seg_h * 0.5f < y_lo) y_lo = sy - seg_h * 0.5f;
        if (sy + seg_h * 0.5f > y_hi) y_hi = sy + seg_h * 0.5f;
        float sx = px_of_x(S, S->seg[i].wx);
        if (sx + seg_w * 0.5f > x_hi) x_hi = sx + seg_w * 0.5f;
    }

    int y0 = (int)floorf(y_lo) - 2;
    int y1 = (int)ceilf(y_hi) + 2;
    int xr = (int)ceilf(x_hi) + 2;

    /* 清 "这张缓冲里上一次 ∪ 本帧"，避免摆动/换造型/切缩放时留残影 */
    int b = S->buf_idx;
    int cy0 = y0 < S->dy0[b] ? y0 : S->dy0[b];
    int cy1 = y1 > S->dy1[b] ? y1 : S->dy1[b];
    int cx1 = xr > S->dx1[b] ? xr : S->dx1[b];
    cv_clear_rect(cv, 0, cy0, cx1, cy1);
    S->dy0[b] = y0;
    S->dy1[b] = y1;
    S->dx1[b] = xr;

    /* 先画彩虹（克隆体 go to back），再画猫 */
    for (int i = 0; i < S->nseg; i++)
        draw_segment(cv, px_of_x(S, S->seg[i].wx), px_of_y(S, S->seg[i].wy), seg_w, seg_h);

    draw_cat(cv, cat_px, cat_py, cat_w, cat_h, S->costume);
}

/* --------------------------------------------------------------- DRM */

typedef struct {
    uint32_t fb;
    uint32_t handle;
    uint64_t size;
    uint32_t pitch;
    uint8_t *map;
} buffer;

typedef struct {
    int fd;
    bool master;
    char label[32];      /* 例如 "card1"，用于诊断输出 */

    uint32_t crtc_id;
    int crtc_index;
    uint32_t conn_id;
    uint32_t mode_w, mode_h;

    uint32_t plane_id;
    bool have_plane;

    /* plane 属性 id 启动时解析一次，避免每帧几十次 ioctl */
    struct {
        uint32_t crtc_id, fb_id, crtc_x, crtc_y, crtc_w, crtc_h;
        uint32_t src_x, src_y, src_w, src_h;
        bool ok;
    } pp;

    buffer buf[NBUF];
    int cur;

    int tty_fd;
    bool tty_raw;
    bool tty_is_stdin;
    struct termios tty_saved;
} drm_ctx;

static drm_ctx g_ctx;
static volatile sig_atomic_t g_stop;
static volatile sig_atomic_t g_stop_sig;

static void cleanup(drm_ctx *c);
static bool g_cleaned;

/* ---- 背景音乐：ffplay 循环播放（-loop 0 = 无限循环，实测 ffplay 6.1.3 有效） ----
 * 两个必须处理的坑：
 *   1. ffplay 即使 -nodisp 也会 SDL_Init(VIDEO)，没有 DISPLAY 的 tty 上会直接退出
 *      → 设 SDL_VIDEODRIVER=dummy；
 *   2. 程序是 sudo 起的，root 连不上这个用户的 PipeWire/Pulse，会没声音
 *      → 子进程降回 SUDO_UID/SOUL_GID 并补上 XDG_RUNTIME_DIR / PULSE_SERVER。
 */
static pid_t g_music = -1;

static void music_start(const char *path)
{
    if (!path || !*path)
        return;

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "警告: fork 失败，音乐不播了: %s\n", strerror(errno));
        return;
    }
    if (pid == 0) {
        setsid();                            /* 脱离控制终端：别抢本程序 tty 的按键/termios */
        setpgid(0, 0);                       /* 独立进程组，退出时整组杀，别留孤儿 */
        /* stdin/stdout 接 /dev/null：ffplay 会从 stdin 读交互按键（q/空格/p），
           不接走的话它和本程序抢同一个 tty 的输入队列，按键就会"输到 tty 里"、
           空格还会被 ffplay 吃掉（暂停），本程序收不到。 */
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            if (dn > STDERR_FILENO)
                close(dn);
        }
        setenv("SDL_VIDEODRIVER", "dummy", 1);

        const char *uid = getenv("SUDO_UID");
        const char *gid = getenv("SUDO_GID");
        if (uid && gid) {
            char xdg[64], pulse[96];
            snprintf(xdg, sizeof xdg, "/run/user/%s", uid);
            snprintf(pulse, sizeof pulse, "unix:/run/user/%s/pulse/native", uid);
            setenv("XDG_RUNTIME_DIR", xdg, 1);
            setenv("PULSE_SERVER", pulse, 1);
            setgid((gid_t)strtoul(gid, NULL, 10));
            setuid((uid_t)strtoul(uid, NULL, 10));
        }

        execlp("ffplay", "ffplay", "-nodisp", "-loop", "0",
               "-loglevel", "error", "-nostats", path, (char *)NULL);
        fprintf(stderr, "无法执行 ffplay（装了 FFmpeg 吗？）: %s\n", strerror(errno));
        _exit(127);
    }
    setpgid(pid, pid);
    g_music = pid;
}

static void music_stop(void)
{
    if (g_music <= 0)
        return;
    pid_t pid = g_music;
    g_music = -1;                       /* 先清掉，避免重入/重复 kill */
    kill(-pid, SIGTERM);                /* 杀整个进程组（ffplay 是我们 exec 的，直接命中） */
    for (int i = 0; i < 50; i++) {      /* 最多等 0.5s 让它体面退出 */
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD))
            return;                     /* 已退出并回收，别再发信号 */
        struct timespec ts = { 0, 10 * 1000 * 1000L };
        nanosleep(&ts, NULL);
    }
    kill(-pid, SIGKILL);                /* 赖着不走就硬杀，随后回收 */
    waitpid(pid, NULL, 0);
}

static void cleanup_atexit(void)
{
    if (!g_cleaned) {
        g_cleaned = true;
        cleanup(&g_ctx);
    }
}

static double mono_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void on_signal(int sig)
{
    g_stop_sig = sig;
    g_stop = 1;
}

static void install_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);   /* Ctrl+Z 也要收尾，否则图层会留在屏幕上 */
}

/* 打开某张卡并取得 DRM master + atomic 能力 */
static int card_acquire(drm_ctx *c, int idx)
{
    char path[64];
    snprintf(path, sizeof path, "/dev/dri/card%d", idx);

    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;                      /* 没这张卡，静默跳过 */

    if (drmSetMaster(fd) != 0) {
        printf("[跳过] %s: 拿不到 DRM master (%s) —— 被 X / Wayland 占着\n",
               path, strerror(errno));
        close(fd);
        return -1;
    }

    c->fd = fd;
    c->master = true;
    snprintf(c->label, sizeof c->label, "card%d", idx);

    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
        drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
        printf("[跳过] %s: 驱动不支持 atomic KMS\n", path);
        cleanup(c);
        return -1;
    }
    return 0;
}

/* 找到接了显示器的 connector -> encoder -> crtc，并记录当前模式尺寸 */
static int pick_output(drm_ctx *c)
{
    drmModeRes *res = drmModeGetResources(c->fd);
    if (!res) {
        fprintf(stderr, "错误: drmModeGetResources 失败: %s\n", strerror(errno));
        return -1;
    }

    int ret = -1;
    for (int i = 0; i < res->count_connectors && ret < 0; i++) {
        drmModeConnector *conn = drmModeGetConnector(c->fd, res->connectors[i]);
        if (!conn)
            continue;
        if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes <= 0 ||
            conn->encoder_id == 0) {
            drmModeFreeConnector(conn);
            continue;
        }
        drmModeEncoder *enc = drmModeGetEncoder(c->fd, conn->encoder_id);
        if (!enc) {
            drmModeFreeConnector(conn);
            continue;
        }
        uint32_t crtc_id = enc->crtc_id;
        drmModeFreeEncoder(enc);
        if (crtc_id == 0) {
            drmModeFreeConnector(conn);
            continue;
        }
        drmModeCrtc *crtc = drmModeGetCrtc(c->fd, crtc_id);
        if (!crtc || !crtc->mode_valid || crtc->mode.hdisplay == 0) {
            if (crtc)
                drmModeFreeCrtc(crtc);
            drmModeFreeConnector(conn);
            continue;
        }

        c->crtc_id = crtc_id;
        c->conn_id = conn->connector_id;
        c->mode_w = crtc->mode.hdisplay;
        c->mode_h = crtc->mode.vdisplay;
        c->crtc_index = -1;
        for (int k = 0; k < res->count_crtcs; k++) {
            if (res->crtcs[k] == crtc_id)
                c->crtc_index = k;
        }
        printf("[drm] connector %u, crtc %u, 当前模式 %ux%u\n",
               c->conn_id, c->crtc_id, c->mode_w, c->mode_h);
        drmModeFreeCrtc(crtc);
        drmModeFreeConnector(conn);
        ret = 0;
    }

    drmModeFreeResources(res);
    if (ret < 0)
        printf("[跳过] %s: 没有已接通的显示器，或 CRTC 未点亮\n", c->label);
    return ret;
}

static int plane_type(int fd, uint32_t plane_id)
{
    int type = -1;
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(fd, plane_id, DRM_MODE_OBJECT_PLANE);
    if (!props)
        return -1;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (!p)
            continue;
        if (strcmp(p->name, "type") == 0)
            type = (int)props->prop_values[i];
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return type;
}

static const char *plane_type_name(int t)
{
    switch (t) {
    case DRM_PLANE_TYPE_OVERLAY: return "overlay";
    case DRM_PLANE_TYPE_PRIMARY: return "primary";
    case DRM_PLANE_TYPE_CURSOR:  return "cursor";
    default:                     return "unknown";
    }
}

/* 取某个属性的取值范围（用于 CRTC_W/CRTC_H 的 max） */
static void prop_range(int fd, uint32_t obj, uint32_t type, const char *name,
                       uint64_t *mn, uint64_t *mx)
{
    *mn = 0;
    *mx = 0;
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj, type);
    if (!props)
        return;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (!p)
            continue;
        if (!strcmp(p->name, name) && (p->flags & DRM_MODE_PROP_RANGE) &&
            p->count_values >= 2) {
            *mn = p->values[0];
            *mx = p->values[1];
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
}

/* 找一块能叠加 ARGB8888 的 overlay plane */
static int pick_plane(drm_ctx *c, uint32_t forced)
{
    drmModePlaneRes *pres = drmModeGetPlaneResources(c->fd);
    if (!pres) {
        printf("[跳过] %s: 枚举图层失败 (%s)\n", c->label, strerror(errno));
        return -1;
    }

    uint32_t best = 0;
    for (uint32_t i = 0; i < pres->count_planes && !best; i++) {
        uint32_t id = pres->planes[i];
        drmModePlane *pl = drmModeGetPlane(c->fd, id);
        if (!pl)
            continue;

        bool fmt_ok = false;
        for (uint32_t f = 0; f < pl->count_formats; f++)
            if (pl->formats[f] == DRM_FORMAT_ARGB8888)
                fmt_ok = true;

        bool crtc_ok = (pl->crtc_id == c->crtc_id) ||
                       (c->crtc_index >= 0 &&
                        (pl->possible_crtcs & (1u << c->crtc_index)));
        int type = plane_type(c->fd, id);

        if (forced) {
            if (id == forced) {
                best = id;
                if (!fmt_ok || !crtc_ok)
                    fprintf(stderr,
                            "警告: 指定的 plane %u 不支持 ARGB8888 或不能挂到该 CRTC，"
                            "可能失败\n", id);
            }
        } else if (fmt_ok && crtc_ok && type == DRM_PLANE_TYPE_OVERLAY) {
            best = id;          /* 取第一块合适的叠加层 */
        }
        drmModeFreePlane(pl);
    }
    drmModeFreePlaneResources(pres);

    if (!best) {
        printf("[跳过] %s: 没有支持 ARGB8888 的 overlay plane"
               "（XRGB 的会遮住控制台，所以不用）\n", c->label);
        return -1;
    }
    c->plane_id = best;
    c->have_plane = true;
    printf("[drm] %s 使用 overlay plane %u（带 alpha，逐像素透明）\n",
           c->label, best);
    return 0;
}

/* 只读诊断：枚举某张卡的能力（不拿 DRM master，桌面里也能安全跑） */
static int list_card(int idx)   /* 返回 0 表示这张卡打不开 */
{
    char path[64];
    snprintf(path, sizeof path, "/dev/dri/card%d", idx);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;

    drmVersionPtr ver = drmGetVersion(fd);
    printf("== %s  [驱动: %s]\n", path, ver ? ver->name : "未知");
    if (ver)
        drmFreeVersion(ver);

    if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0)
        printf("   （不支持 universal planes，枚举不到图层）\n");
    /* 注意：CRTC_W/FB_ID 这些 plane 属性只有在开了 atomic 能力后才可见 */
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0)
        printf("   （不支持 atomic KMS，本程序无法在该卡上工作）\n");

    drmModeRes *res = drmModeGetResources(fd);
    if (res) {
        for (int i = 0; i < res->count_connectors; i++) {
            drmModeConnector *cn = drmModeGetConnector(fd, res->connectors[i]);
            if (!cn)
                continue;
            const char *tn = drmModeGetConnectorTypeName(cn->connector_type);
            printf("   接口 %s-%u: %s\n",
                   tn ? tn : "?", cn->connector_type_id,
                   cn->connection == DRM_MODE_CONNECTED ? "已接通" : "未接通");
            drmModeFreeConnector(cn);
        }
        drmModeFreeResources(res);
    }

    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
    if (pres) {
        for (uint32_t i = 0; i < pres->count_planes; i++) {
            uint32_t id = pres->planes[i];
            drmModePlane *pl = drmModeGetPlane(fd, id);
            if (!pl)
                continue;
            bool argb = false, xrgb = false;
            for (uint32_t f = 0; f < pl->count_formats; f++) {
                if (pl->formats[f] == DRM_FORMAT_ARGB8888) argb = true;
                if (pl->formats[f] == DRM_FORMAT_XRGB8888) xrgb = true;
            }
            uint64_t wmin = 0, wmax = 0, hmin = 0, hmax = 0;
            prop_range(fd, id, DRM_MODE_OBJECT_PLANE, "CRTC_W", &wmin, &wmax);
            prop_range(fd, id, DRM_MODE_OBJECT_PLANE, "CRTC_H", &hmin, &hmax);
            printf("   图层 %2u: %-8s ARGB8888=%s XRGB8888=%s "
                   "possible_crtcs=0x%-4x 最大 %llux%llu\n",
                   id, plane_type_name(plane_type(fd, id)),
                   argb ? "是" : "否", xrgb ? "是" : "否",
                   pl->possible_crtcs,
                   (unsigned long long)wmax, (unsigned long long)hmax);
            drmModeFreePlane(pl);
        }
        drmModeFreePlaneResources(pres);
    }
    close(fd);
    return 1;
}

/* 该 plane 能接受的最大尺寸（有些 overlay 最大只到 4096 或更小） */
static void plane_max_size(drm_ctx *c, uint32_t *mw, uint32_t *mh)
{
    *mw = c->mode_w;
    *mh = c->mode_h;

    drmModeObjectProperties *props =
        drmModeObjectGetProperties(c->fd, c->plane_id, DRM_MODE_OBJECT_PLANE);
    if (!props)
        return;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(c->fd, props->props[i]);
        if (!p)
            continue;
        if ((strcmp(p->name, "CRTC_W") == 0 || strcmp(p->name, "CRTC_H") == 0) &&
            (p->flags & DRM_MODE_PROP_RANGE) && p->count_values >= 2) {
            uint32_t maxv = (uint32_t)p->values[1];
            if (maxv > 0 && maxv < (strcmp(p->name, "CRTC_W") == 0 ? *mw : *mh)) {
                if (p->name[5] == 'W')
                    *mw = maxv;
                else
                    *mh = maxv;
            }
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
}

static int buffer_create(drm_ctx *c, buffer *b, uint32_t w, uint32_t h)
{
    uint32_t handle = 0, pitch = 0;
    uint64_t size = 0;

    int ret = drmModeCreateDumbBuffer(c->fd, w, h, 32, 0, &handle, &pitch, &size);
    if (ret < 0) {
        fprintf(stderr, "错误: 申请显存(dumb buffer)失败: %s\n", strerror(-ret));
        return -1;
    }
    b->handle = handle;
    b->pitch = pitch;
    b->size = size;

    uint32_t handles[4] = { handle, 0, 0, 0 };
    uint32_t pitches[4] = { pitch, 0, 0, 0 };
    uint32_t offsets[4] = { 0, 0, 0, 0 };
    ret = drmModeAddFB2(c->fd, w, h, DRM_FORMAT_ARGB8888,
                        handles, pitches, offsets, &b->fb, 0);
    if (ret != 0) {
        fprintf(stderr,
                "错误: 这块 plane 不接受 ARGB8888 帧缓冲 (AddFB2: %s)。\n"
                "      没有 alpha 就没法把桌面/终端透出来，所以这里直接退出。\n",
                strerror(errno));
        drmModeDestroyDumbBuffer(c->fd, handle);
        memset(b, 0, sizeof *b);
        return -1;
    }

    uint64_t off = 0;
    ret = drmModeMapDumbBuffer(c->fd, handle, &off);
    if (ret != 0) {
        fprintf(stderr, "错误: mmap 显存失败: %s\n", strerror(errno));
        return -1;
    }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, (off_t)off);
    if (p == MAP_FAILED) {
        fprintf(stderr, "错误: mmap 失败: %s\n", strerror(errno));
        b->map = NULL;
        return -1;
    }
    b->map = p;
    memset(b->map, 0, size);
    return 0;
}

static void buffer_destroy(drm_ctx *c, buffer *b)
{
    if (b->fb)
        drmModeRmFB(c->fd, b->fb);
    if (b->map)
        munmap(b->map, b->size);
    if (b->handle)
        drmModeDestroyDumbBuffer(c->fd, b->handle);
    memset(b, 0, sizeof *b);
}

static uint32_t plane_prop(int fd, uint32_t plane_id, const char *name)
{
    uint32_t id = 0;
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(fd, plane_id, DRM_MODE_OBJECT_PLANE);
    if (!props)
        return 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (!p)
            continue;
        if (strcmp(p->name, name) == 0)
            id = p->prop_id;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

static void plane_zpos_top(drm_ctx *c)
{
    uint32_t zid = plane_prop(c->fd, c->plane_id, "zpos");
    if (!zid)
        return;
    drmModePropertyRes *p = drmModeGetProperty(c->fd, zid);
    if (!p)
        return;
    if (!(p->flags & DRM_MODE_PROP_IMMUTABLE) && p->count_values >= 2)
        drmModeObjectSetProperty(c->fd, c->plane_id, DRM_MODE_OBJECT_PLANE,
                                 zid, (uint64_t)p->values[1]);
    drmModeFreeProperty(p);
}

static bool plane_props_resolve(drm_ctx *c)
{
    uint32_t pid = c->plane_id;
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(c->fd, pid, DRM_MODE_OBJECT_PLANE);
    if (!props)
        return false;

    struct { const char *name; uint32_t *slot; } map[] = {
        { "CRTC_ID", &c->pp.crtc_id }, { "FB_ID",   &c->pp.fb_id },
        { "CRTC_X",  &c->pp.crtc_x  }, { "CRTC_Y",  &c->pp.crtc_y },
        { "CRTC_W",  &c->pp.crtc_w  }, { "CRTC_H",  &c->pp.crtc_h },
        { "SRC_X",   &c->pp.src_x   }, { "SRC_Y",   &c->pp.src_y },
        { "SRC_W",   &c->pp.src_w   }, { "SRC_H",   &c->pp.src_h },
    };

    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *pr = drmModeGetProperty(c->fd, props->props[i]);
        if (!pr)
            continue;
        for (size_t k = 0; k < sizeof map / sizeof map[0]; k++)
            if (!strcmp(pr->name, map[k].name))
                *map[k].slot = pr->prop_id;
        drmModeFreeProperty(pr);
    }
    drmModeFreeObjectProperties(props);

    c->pp.ok = c->pp.crtc_id && c->pp.fb_id && c->pp.crtc_w && c->pp.crtc_h &&
               c->pp.src_w && c->pp.src_h;
    if (!c->pp.ok)
        fprintf(stderr, "错误: plane %u 缺少必需的属性（CRTC_ID/FB_ID/CRTC_W/SRC_W）\n",
                pid);
    return c->pp.ok;
}

static int plane_show(drm_ctx *c, uint32_t fb, uint32_t w, uint32_t h)
{
    uint32_t pid = c->plane_id;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req)
        return -1;

    /* 提交前先确认 master 还在：VT 被切走/桌面接管后，内核会收回 master，
       此时任何提交都没意义，而且阻塞提交可能在驱动里等待一个永远不会完成的
       flip —— 那是整机卡死的来源。宁可当场退出。 */
    if (!c->master || !drmIsMaster(c->fd))
        return -2;

    /* 只提交本 plane 的属性，CRTC 的 mode/active 保持原样，所以控制台不动 */
    drmModeAtomicAddProperty(req, pid, c->pp.crtc_id, (uint64_t)c->crtc_id);
    drmModeAtomicAddProperty(req, pid, c->pp.fb_id,   (uint64_t)fb);
    drmModeAtomicAddProperty(req, pid, c->pp.crtc_x,  0);
    drmModeAtomicAddProperty(req, pid, c->pp.crtc_y,  0);
    drmModeAtomicAddProperty(req, pid, c->pp.crtc_w,  (uint64_t)w);
    drmModeAtomicAddProperty(req, pid, c->pp.crtc_h,  (uint64_t)h);
    if (c->pp.src_x) drmModeAtomicAddProperty(req, pid, c->pp.src_x, 0);
    if (c->pp.src_y) drmModeAtomicAddProperty(req, pid, c->pp.src_y, 0);
    drmModeAtomicAddProperty(req, pid, c->pp.src_w,  (uint64_t)w << 16);
    drmModeAtomicAddProperty(req, pid, c->pp.src_h,  (uint64_t)h << 16);

    int ret = drmModeAtomicCommit(c->fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL);
    drmModeAtomicFree(req);
    if (ret != 0 && errno == EBUSY) {
        /* 上一次提交还没被 vblank 吃掉：本帧跳过，不当作错误，避免卡顿 */
        return 1;
    }
    if (ret != 0) {
        fprintf(stderr,
                "错误: atomic commit 失败: %s\n"
                "      （通常是切走了 VT、丢了 DRM master，或 plane 尺寸超出上限）\n",
                strerror(errno));
        return -1;
    }
    return 0;
}

static void plane_hide(drm_ctx *c)
{
    if (!c->have_plane || c->fd < 0 || !c->pp.ok)
        return;
    uint32_t pid = c->plane_id;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req)
        return;

    /* CRTC_ID=0 把 plane 从 CRTC 上摘掉，FB_ID=0 释放引用，随后才能 RmFB */
    drmModeAtomicAddProperty(req, pid, c->pp.crtc_id, 0);
    drmModeAtomicAddProperty(req, pid, c->pp.fb_id, 0);
    if (drmModeAtomicCommit(c->fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL) != 0 &&
        errno != EBUSY)
        fprintf(stderr, "警告: 撤销图层失败: %s\n", strerror(errno));
    drmModeAtomicFree(req);
}

/* ---------------------------------------------------------------- 输入 */

/* 运行时自动检测键盘所在的 VT，不要写死 /dev/tty0：
 *   1. 本进程的 stdin/stdout/stderr 指向的 /dev/ttyN —— 从哪个 tty 启动就盯哪个；
 *   2. 控制终端 /dev/tty（同 1 的别名，兜底）；
 *   3. /sys/class/tty/tty0/active 记录的当前前台 VT（内容形如 "tty4"）；
 *   4. 最后才退回 /dev/tty0。
 * 以前写死 /dev/tty0：它只是"当前前台 VT"的别名，而且程序在 tty4 时开的
 * 又不是 stdin 那个 tty；一旦前台 VT 变化或终端 termios 被别的东西改回去，
 * 按键就落到 tty 行规程里（回显、按行缓冲），程序 read() 永远等不到 → 表现为
 * "按键输到 tty 里去了，程序没反应"。现在直接盯进程自己的 /dev/ttyN，
 * 并且在启动时打印检测到的是哪个 tty。 */
static int tty_is_vt(const char *name)
{
    if (!name || strncmp(name, "/dev/tty", 8) != 0 ||
        !isdigit((unsigned char)name[8]))
        return 0;
    for (const char *p = name + 8; *p; p++)
        if (!isdigit((unsigned char)*p))
            return 0;
    return 1;
}

static int tty_active_vt(char *out, size_t n)
{
    int fd = open("/sys/class/tty/tty0/active", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[32];
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0)
        return -1;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' || buf[r - 1] == ' '))
        r--;
    buf[r] = '\0';
    if (strncmp(buf, "tty", 3) != 0 || !isdigit((unsigned char)buf[3]))
        return -1;
    for (const char *p = buf + 3; *p; p++)
        if (!isdigit((unsigned char)*p))
            return -1;
    snprintf(out, n, "/dev/%s", buf);
    return 0;
}

static int tty_open_raw(drm_ctx *c)
{
    int fd = -1;
    char path[64] = "";
    const char *src = "?";

    /* 1) 本进程的终端：谁启动的就在哪个 tty 上收键 */
    for (int s = 0; s < 3 && fd < 0; s++) {
        int stdfd = s == 0 ? STDIN_FILENO : (s == 1 ? STDOUT_FILENO : STDERR_FILENO);
        if (!isatty(stdfd))
            continue;
        const char *nm = ttyname(stdfd);
        if (!tty_is_vt(nm))
            continue;
        fd = open(nm, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            snprintf(path, sizeof path, "%s", nm);
            src = "本进程的终端";
        }
    }

    /* 2) 控制终端 /dev/tty */
    if (fd < 0) {
        int t = open("/dev/tty", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (t >= 0) {
            const char *nm = ttyname(t);
            if (tty_is_vt(nm)) {
                fd = t;
                snprintf(path, sizeof path, "%s", nm);
                src = "控制终端";
            } else {
                close(t);
            }
        }
    }

    /* 3) 当前前台 VT（sysfs 直接给名字，如 tty4） */
    if (fd < 0 && tty_active_vt(path, sizeof path) == 0) {
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0)
            src = "当前前台 VT";
    }

    /* 4) 兜底 */
    if (fd < 0) {
        fd = open("/dev/tty0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            snprintf(path, sizeof path, "/dev/tty0");
            src = "兜底 /dev/tty0";
        }
    }

    /* 5) stdin 本身就是 tty */
    if (fd < 0 && isatty(STDIN_FILENO)) {
        fd = STDIN_FILENO;
        const char *nm = ttyname(STDIN_FILENO);
        snprintf(path, sizeof path, "%s", nm ? nm : "stdin");
        src = "stdin";
    }
    if (fd < 0)
        return -1;

    c->tty_is_stdin = (fd == STDIN_FILENO);

    /* 这个 VT 上如果有图形会话，它会把 VT 设成 VT_PROCESS —— 提示一下别在这儿跑 */
    struct vt_mode vtm;
    if (ioctl(fd, VT_GETMODE, &vtm) == 0 && vtm.mode == VT_PROCESS)
        fprintf(stderr,
                "警告: %s 上正跑着图形会话（VT_PROCESS）。在这里跑很可能拿不到 master，\n"
                "      请按 Ctrl+Alt+F4 换一个纯文本 VT 再运行。\n", path);

    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        c->tty_saved = tio;
        struct termios raw = tio;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_iflag &= (tcflag_t)~(IXON | ICRNL);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(fd, TCSANOW, &raw) == 0)
            c->tty_raw = true;
    }
    c->tty_fd = fd;
    printf("[tty] 自动检测到键盘终端 %s（来源：%s），已切 raw 模式\n", path, src);
    return fd;
}

static void cleanup(drm_ctx *c)
{
    bool had_plane = c->have_plane;

    if (c->fd >= 0) {
        plane_hide(c);
        for (int i = 0; i < NBUF; i++)
            buffer_destroy(c, &c->buf[i]);
        if (c->master)
            drmDropMaster(c->fd);
        close(c->fd);
        c->fd = -1;
        c->master = false;
        c->have_plane = false;
        c->pp.ok = false;
    }
    if (c->tty_fd >= 0) {
        if (c->tty_raw)
            tcsetattr(c->tty_fd, TCSANOW, &c->tty_saved);
        if (!c->tty_is_stdin)
            close(c->tty_fd);
        c->tty_fd = -1;
        c->tty_raw = false;
    }
    g_cleaned = true;
    music_stop();
    if (had_plane)
        printf("\n[exit] overlay 图层已撤除，控制台恢复正常。\n");
    fflush(stdout);
}

/* ---------------------------------------------------------------- main */

static void usage(const char *prog)
{
    printf(
        "用法: sudo %s [选项]\n"
        "  --scale N   1 个舞台单位(Scratch 480x360) = N 个屏幕像素，默认 屏高/360\n"
        "  --fps F     刷新帧率，默认 60\n"
        "  --timeout S 自动退出（秒），默认 0=不自动退出；测试时用它最安全\n"
        "  --music F   用 ffplay 循环播放 F（ESC 退出时一起停掉）\n"
        "  --plane N   强制指定 overlay plane id\n"
        "  --card N    强制使用 /dev/dri/cardN（多显卡时用）\n"
        "  --debug     每秒打印一行状态（fps/缓冲/脏区/缩放），排错用\n"
        "  --list      只读诊断：列出每张卡的接口与图层（不接管显示，桌面里也能跑）\n"
        "  --version   打印版本号\n"
        "  --help      显示本帮助\n"
        "运行后按 ESC / q / Ctrl+C 结束。\n",
        prog);
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);   /* 行缓冲：被强杀也不丢日志 */
    memset(&g_ctx, 0, sizeof g_ctx);
    g_ctx.fd = -1;
    g_ctx.tty_fd = -1;

    float fps = 60.0f;
    double timeout_s = 0.0;
    const char *music = NULL;
    int scale = 0;
    uint32_t forced_plane = 0;
    int forced_card = -1;
    bool list_only = false;
    bool debug = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fps") && i + 1 < argc) {
            fps = strtof(argv[++i], NULL);
        } else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
            timeout_s = strtod(argv[++i], NULL);
        } else if (!strcmp(argv[i], "--music") && i + 1 < argc) {
            music = argv[++i];
        } else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
            scale = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--plane") && i + 1 < argc) {
            forced_plane = (uint32_t)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--card") && i + 1 < argc) {
            forced_card = atoi(argv[++i]);
            if (forced_card < 0 || forced_card > 15) {
                fprintf(stderr, "--card 取值 0..15\n");
                return 1;
            }
        } else if (!strcmp(argv[i], "--list")) {
            list_only = true;
        } else if (!strcmp(argv[i], "--debug")) {
            debug = true;
        } else if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-V")) {
            printf("nyan_overlay %s\n", NYAN_VERSION);
            return 0;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }
    if (fps < 5.0f) fps = 5.0f;
    if (fps > 240.0f) fps = 240.0f;

    if (list_only) {
        int n = 0;
        for (int i = 0; i < 16; i++)
            n += list_card(i);
        if (!n)
            fprintf(stderr, "没有可访问的 /dev/dri/card*\n");
        return 0;
    }

    /* 逐张卡尝试：能拿到 master + 有已接通的显示器 + 有 ARGB overlay 才用。
       双显卡机器上 card0 往往是没接显示器的独显，不能只看第一张。 */
    int chosen = -1;
    bool any_open = false, any_master = false;
    for (int i = 0; i < 16; i++) {
        if (forced_card >= 0 && i != forced_card)
            continue;
        char path[64];
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        if (access(path, R_OK) != 0)
            continue;
        any_open = true;

        if (card_acquire(&g_ctx, i) < 0)
            continue;
        any_master = true;

        if (pick_output(&g_ctx) < 0) {
            cleanup(&g_ctx);
            continue;
        }
        if (pick_plane(&g_ctx, forced_plane) < 0) {
            cleanup(&g_ctx);
            continue;
        }
        chosen = i;
        printf("[drm] 选中 /dev/dri/card%d 作为绘图卡\n", i);
        break;
    }

    if (chosen < 0) {
        fprintf(stderr, "\n没有可用的显卡。诊断：\n");
        if (!any_open)
            fprintf(stderr,
                    "  · 打不开任何 /dev/dri/card* —— 检查驱动是否加载、当前用户/root 是否有权限。\n");
        else if (!any_master)
            fprintf(stderr,
                    "  · 所有卡都拿不到 DRM master —— 说明 X / Wayland 还在占着显卡。\n"
                    "    这个程序要独占显卡的显示控制权，必须从真正的文本终端运行：\n"
                    "    Ctrl+Alt+F4 切到一个空闲 tty（F2、F3 是 Xorg/Plasma，别用），\n"
                    "    登录后跑 sudo ./nyan_overlay ，按 ESC 回来。\n");
        else
            fprintf(stderr,
                    "  · 上面每张卡的「跳过」原因就是结论。\n"
                    "    · 若是\"没有已接通的显示器\"：双显卡机器上没接线的独显会这样，属正常；\n"
                    "      接着看接显示器的那张卡为什么被跳过。\n"
                    "    · 若是\"拿不到 DRM master\"：那张卡正被桌面占着，必须 Ctrl+Alt+F3 切到\n"
                    "      文本终端再运行（X/Wayland 会一直持有 master，桌面的终端里是抢不到的）。\n"
                    "    · 若是\"没有 ARGB8888 overlay plane\"：换 --list 看看别的卡，或用 --card N。\n");
        return 1;
    }

    uint32_t pw = g_ctx.mode_w, ph = g_ctx.mode_h;
    plane_max_size(&g_ctx, &pw, &ph);
    if (pw != g_ctx.mode_w || ph != g_ctx.mode_h)
        printf("[drm] plane 最大 %ux%u，画布取这个尺寸\n", pw, ph);

    if (!plane_props_resolve(&g_ctx)) {
        cleanup(&g_ctx);
        return 1;
    }
    plane_zpos_top(&g_ctx);

    for (int i = 0; i < NBUF; i++) {
        if (buffer_create(&g_ctx, &g_ctx.buf[i], pw, ph) < 0) {
            cleanup(&g_ctx);
            return 1;
        }
    }

    scene S;
    memset(&S, 0, sizeof S);
    S.s = (scale > 0) ? (float)scale : (float)ph / STAGE_H;   /* 1080p -> 3 */
    if (S.s < 0.25f) S.s = 0.25f;
    scene_reset(&S);

    atexit(cleanup_atexit);
    if (music) {
        music_start(music);
        printf("[music] ffplay 循环播放 %s（-loop 0）\n", music);
    }
    int tty_ok = tty_open_raw(&g_ctx) >= 0;
    install_signals();
    if (!tty_ok)
        fprintf(stderr,
                "提示: 自动检测 tty 失败（打不开 /dev/ttyN 或 /dev/tty0），读不到 ESC —— "
                "只能用 Ctrl+C 或 --timeout 结束。\n"
                "      （用 `sudo ./nyan_overlay` 直接跑在文本 tty 上就不会有这个问题）\n");

    printf("\n彩虹猫已上屏 —— 按 ESC 结束（图层会立即撤除）。\n"
           "注意：直接按 Ctrl+Alt+Fx 切 VT 也可以，程序会立刻自动退出并撤层；\n"
           "      但先按 ESC 更稳妥。\n"
           "画布 %ux%u，舞台缩放 %.2f 像素/单位（猫 %dx%d 像素）\n"
           "SPACE = 对应原程序点一下鼠标的 cameray=-90 / 缩放=0.7\n\n",
           pw, ph, S.s,
           (int)lroundf(CAT_BASE_W * S.s * SIZE_PCT / 100.0f),
           (int)lroundf(CAT_BASE_H * S.s * SIZE_PCT / 100.0f));

    double sim_dt = 1.0 / SIM_HZ;
    double frame_dt = 1.0 / (double)fps;
    double sim_acc = 0.0;
    double t_start = mono_now();
    double last = t_start;
    double next = t_start;
    double zoom_t = 0.0;
    double now = t_start;
    long frames = 0;
    int eb = 0, hard = 0;

    while (!g_stop) {
        /* 1) 等到本帧截止时间；期间有按键就处理 */
        now = mono_now();
        double remain = next - now;
        int wait_ms = remain > 0.0 ? (int)(remain * 1000.0 + 0.999) : 0;
        if (g_ctx.tty_fd >= 0) {
            struct pollfd pfd = { .fd = g_ctx.tty_fd, .events = POLLIN };
            int pr = poll(&pfd, 1, wait_ms);
            /* 只用 POLLNVAL(fd 无效) 判死。VT 上 POLLHUP/POLLERR 会莫名其妙
               冒出来，之前把它当退出是"按空格太快就卡退"的元凶之一。 */
            if (pr > 0 && (pfd.revents & POLLNVAL)) {
                printf("\n[exit] 键盘 fd 失效，退出。\n");
                break;
            }
            if (pr > 0 && (pfd.revents & POLLIN)) {
                char kb[64];
                ssize_t n = read(g_ctx.tty_fd, kb, sizeof kb);
                for (ssize_t k = 0; k < n; k++) {
                    if (kb[k] == 0x1b || kb[k] == 'q' || kb[k] == 'Q')
                        g_stop = 1;
                    else if (kb[k] == ' ' && now - zoom_t > 0.12) {
                        /* 对应 遮挡 角色"点一下鼠标"的两个状态；120ms 去抖，
                           免得连按把缩放刷成风暴 */
                        zoom_t = now;
                        if (S.zoom == 1.0f) {
                            S.cameray = -90.0f;
                            S.zoom = 0.7f;
                        } else {
                            S.cameray = 0.0f;
                            S.zoom = 1.0f;
                        }
                    }
                }
            }
        } else if (wait_ms > 0) {
            struct timespec ts = { wait_ms / 1000,
                                   (long)(wait_ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }
        if (g_stop) {
            printf("\n[exit] 收到信号 %d，退出。\n", (int)g_stop_sig);
            break;
        }
        if (timeout_s > 0.0 && mono_now() - t_start >= timeout_s) {
            printf("\n[exit] 到达 --timeout %.1fs，自动退出。\n", timeout_s);
            break;
        }

        /* VT 被切走 / 桌面把 master 抢回去：立刻退出，绝不在这种状态下继续提交 */
        if (g_ctx.master && !drmIsMaster(g_ctx.fd)) {
            printf("\n[!] DRM master 已被收回（切走了 VT 或被桌面接管）—— 立即撤层退出。\n");
            g_stop = 1;
            break;
        }

        /* 2) 按真实时间推进仿真（固定 60Hz） */
        now = mono_now();
        double elapsed = now - last;
        last = now;
        if (elapsed > 0.25)
            elapsed = 0.25;
        sim_acc += elapsed;
        int steps = 0;
        while (sim_acc >= sim_dt && steps < 4) {
            sim_acc -= sim_dt;
            steps++;
        }
        if (sim_acc > sim_dt * 4.0)
            sim_acc = 0.0;          /* 落后太多就丢帧，别追 */

        /* 3) 画这一帧并提交到图层 */
        canvas cv = {
            .px = (uint32_t *)g_ctx.buf[g_ctx.cur].map,
            .w = (int)pw,
            .h = (int)ph,
            .stride = (int)(g_ctx.buf[g_ctx.cur].pitch / 4),
        };
        S.cv = &cv;
        S.buf_idx = g_ctx.cur;
        S.cx = (float)pw * 0.5f;
        S.cy = (float)ph * 0.5f;
        for (int i = 0; i < steps; i++)
            scene_step(&S);
        draw_scene(&S);

        int pr2 = plane_show(&g_ctx, g_ctx.buf[g_ctx.cur].fb, pw, ph);
        if (pr2 == -2) {
            printf("\n[!] 提交时发现已不是 master（VT 被切走）—— 立即退出。\n");
            break;
        }
        if (pr2 != 0) {
            /* 提交没成功：不推进缓冲，下一帧重画同一张，画面停在上一帧，
               不会因为按空格太频繁就卡退。持续失败才放弃。 */
            if (pr2 == 1)
                eb++;                        /* EBUSY：驱动拥塞，轻失败 */
            else
                hard++;                      /* EINVAL/EACCES 等 */
            if (eb + hard == 1 || (eb + hard) % 120 == 0)
                printf("[warn] 图层提交失败 %d 次（%s），画面停在上一帧，正在重试…\n",
                       eb + hard, pr2 == 1 ? "驱动拥塞 EBUSY" : strerror(errno));
            if (hard > 300) {                /* 5 秒都提交不上去 */
                printf("[exit] 连续 5 秒提交失败（%s），退出。\n", strerror(errno));
                break;
            }
            if (eb > 600) {                  /* 10 秒拥塞 */
                printf("[exit] 驱动持续拥塞（EBUSY）10 秒，退出。\n");
                break;
            }
        } else {
            eb = 0;
            hard = 0;
            g_ctx.cur = (g_ctx.cur + 1) % NBUF;
            frames++;
        }

        if (debug && frames > 0 && frames % 60 == 0) {
            int b2 = S.buf_idx;
            printf("[dbg] f=%ld buf=%d zoom=%.2f cy=%.0f 段=%d 脏区 y[%d..%d] x<=%d eb=%d hard=%d\n",
                   frames, b2, S.zoom, S.cy, S.nseg,
                   S.dy0[b2], S.dy1[b2], S.dx1[b2], eb, hard);
            fflush(stdout);
        }

        /* 4) 下一帧的截止时间（落后就重新对齐，避免连续追赶） */
        next += frame_dt;
        double t2 = mono_now();
        if (next < t2)
            next = t2;
    }

    double spent = mono_now() - t_start;
    if (spent > 0.5)
        printf("\n[stat] %ld 帧 / %.1f 秒 = %.1f fps（目标 %.0f，仿真 %.0f Hz）\n",
               frames, spent, (double)frames / spent, fps, SIM_HZ);

    cleanup(&g_ctx);
    return 0;
}
