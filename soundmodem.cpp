#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <csignal>
#include <cstring>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <cmath>
#include <complex>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ncursesw/ncurses.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmsystem.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ncurses.h>
#include <linux/serial.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <alsa/asoundlib.h>

#endif

#define ZMQ_SOURCE 1
#define ZMQ_IF_OUT 1


//#define PCM_DEVICE "pulse_monitor"
#define PCM_DEVICE "default"
#define RATE 48000
#define CHANNELS 1
#define MS_PER_BLOCK 40
#define FRAMES_PER_BLOCK (RATE * MS_PER_BLOCK / 1000) // 40ms -> 1920帧
#define BUFFER_BLOCKS 16                              // 环形缓冲块数
#define TTYNAME "/dev/ttyUSB0"

#define VOICE_PORT 20033
#define BUFSIZE 2048

#define PRINT_TTYRT 1

#define PIC_ADD "0.0.0.0"
#define PIC_PORT 9985

#if PRINT_TTYRT > 0
#define print_tty(...) printf(__VA_ARGS__)
#else
#define print_tty(...) \
    ;                  \
    {                  \
    }
#endif

#if PRINT_TTYRT > 1
#define print_tty_t(...) printf(__VA_ARGS__)
#else
#define print_tty_t(...) \
    ;                    \
    {                    \
    }
#endif

struct config_t
{
    uint8_t source;
    int udpport;
} cfg;



// tty recv fifo
std::deque<uint8_t> fifo;
std::mutex fifo_mutex;
std::condition_variable fifo_cv;

std::deque<uint8_t *> fifo_ambe;
std::deque<uint8_t *> fifo_pcm;

struct AudioBlock
{
    short data[FRAMES_PER_BLOCK * CHANNELS];
    int frames;
};

struct LFloatBlock
{
    double data[FRAMES_PER_BLOCK * CHANNELS];
    int frames;
};

struct FloatBlock
{
    float data[FRAMES_PER_BLOCK * CHANNELS];
    int frames;
};

struct U8Block
{
    uint8_t data[FRAMES_PER_BLOCK * CHANNELS * 8];
    int frames;
};


typedef struct comp
{
    float re;
    float im;
} comp_t;

struct ComplexBlock
{
    comp_t data[FRAMES_PER_BLOCK * CHANNELS];
    int frames;
};

// 三个线程共享控制
std::atomic<bool> running(true);

// 环形缓冲结构
struct RingBuffer
{
    std::vector<AudioBlock> buffer;
    std::atomic<int> writeIndex{0};
    std::atomic<int> readIndex{0};
    int size;

    RingBuffer(int n) : buffer(n), size(n) {}

    // 写入块，返回 true 成功，false 队列满丢旧数据
    bool push(const AudioBlock &blk)
    {
        int next = (writeIndex + 1) % size;
        if (next == readIndex.load())
        {
            // 队列满，丢最老数据
            readIndex.store((readIndex + 1) % size);
        }
        buffer[writeIndex] = blk;
        writeIndex.store(next);
        return true;
    }

    // 读取块，返回 true 成功，false 队列空
    bool pop(AudioBlock &blk)
    {
        if (readIndex.load() == writeIndex.load())
            return false; // 空
        blk = buffer[readIndex];
        readIndex.store((readIndex + 1) % size);
        return true;
    }
};

// 环形缓冲结构
struct CRingBuffer
{
    std::vector<ComplexBlock> buffer;
    std::atomic<int> writeIndex{0};
    std::atomic<int> readIndex{0};
    std::atomic<unsigned long long> pushedBlocks{0};
    std::atomic<unsigned long long> overwrittenBlocks{0};
    std::atomic<unsigned long long> shortBlocks{0};
    int size;

    CRingBuffer(int n) : buffer(n), size(n) {}

    // 获取一个可写块（永远成功，满了覆盖旧的）
    ComplexBlock* acquireWriteBlock()
    {
        int w = writeIndex.load(std::memory_order_relaxed);
        int next = (w + 1) % size;

        if (next == readIndex.load(std::memory_order_acquire))
        {
            // 覆盖最老的
            readIndex.store((readIndex + 1) % size,
                            std::memory_order_release);
            overwrittenBlocks.fetch_add(1, std::memory_order_relaxed);
        }

        return &buffer[w];
    }

    // 提交写入
    void commitWrite()
    {
        int w = writeIndex.load(std::memory_order_relaxed);
        writeIndex.store((w + 1) % size,
                         std::memory_order_release);
        pushedBlocks.fetch_add(1, std::memory_order_relaxed);
    }

    int fillLevel() const
    {
        int w = writeIndex.load(std::memory_order_acquire);
        int r = readIndex.load(std::memory_order_acquire);
        int diff = w - r;
        if (diff < 0) diff += size;
        return diff;
    }

    bool pop(ComplexBlock &blk)
    {
        int r = readIndex.load(std::memory_order_relaxed);
        if (r == writeIndex.load(std::memory_order_acquire))
            return false;

        blk = buffer[r];
        readIndex.store((r + 1) % size,
                        std::memory_order_release);
        return true;
    }
};



RingBuffer recordBuffer(BUFFER_BLOCKS);
RingBuffer playBuffer(BUFFER_BLOCKS);
CRingBuffer udpBuffer(BUFFER_BLOCKS * 128);


/*********************** gui *************/

#define print_log(...) \
    wprintw(win_log, __VA_ARGS__);\
    wrefresh(win_log);\

#define print_wav_loc(x,y,...)\
    wmove(win_wav, x, y); \
    wprintw(win_wav, __VA_ARGS__); \
    wrefresh(win_wav); \

WINDOW *win_wav;
WINDOW *win_con;
WINDOW *win_log;

int max_y, max_x;

void gui_init()
{
    // 初始化ncurses
    initscr();
    cbreak();
    noecho();
    curs_set(0); // 隐藏光标

    getmaxyx(stdscr, max_y, max_x);


    // 计算窗口大小
    int wav_x = 0, wav_y = 0;
    int wav_h = max_y * 3 / 5, wav_w = max_x;

    int con_x = 0, con_y = wav_h;
    int con_h = max_y - wav_h, con_w = con_h * 2;

    int log_x = con_w, log_y = wav_h;
    int log_h = con_h, log_w = max_x - con_w;

    // 创建窗口
    win_wav = newwin(wav_h, wav_w, wav_y, wav_x);
    win_con = newwin(con_h, con_w, con_y, con_x);
    win_log = newwin(log_h, log_w, log_y, log_x);

    // 绘制边框
    box(win_wav, 0, 0);
    box(win_con, 0, 0);

    scrollok(win_log, 1);

    // 刷新窗口
    wrefresh(win_wav);
    wrefresh(win_con);
    wrefresh(win_log);
}

/*************** wav *******************/

void draw_wav(struct AudioBlock &bk)
{
    int h,w;
    getmaxyx(win_wav, h, w);

    w -= 2;

    float frame_per_pixel = (float)bk.frames / w;
    int pixels = bk.frames / frame_per_pixel;

    werase(win_wav);
    box(win_wav, 0, 0);
    for (int i = 1; i < pixels; i++)
    {
        wmove(win_wav, (bk.data[(int)(i*frame_per_pixel)] * h * 2 / 65535) + h / 2, i);
        wprintw(win_wav, "*");
        // print_log("%d, %d\n", i, (bk.data[(int)(i*frame_per_pixel)] * h * 2 / 65535) + h / 2)
    }
    wrefresh(win_wav);
    
}

void draw_wav(struct LFloatBlock &bk)
{
    int h,w;
    getmaxyx(win_wav, h, w);

    w -= 2;

    float frame_per_pixel = (float)bk.frames / w;
    int pixels = bk.frames / frame_per_pixel;

    werase(win_wav);
    box(win_wav, 0, 0);
    for (int i = 1; i < pixels; i++)
    {
        wmove(win_wav, (bk.data[(int)(i*frame_per_pixel)] * h / 2) + h / 2, i);
        wprintw(win_wav, "*");
        // print_log("%lf ", (bk.data[(int)(i*frame_per_pixel)]));
    }
    // print_log("\n");
    wrefresh(win_wav);
    
}

/* ------------------------- fft ------------------------------------- */

#include <fftw3.h>

std::vector<float> window;
int last_N;

#define PI 3.14159265358979323846          // 圆周率

void window_init(int N)
{
    // 0.35875, 0.48829, 0.14128, 0.01168

    window.assign(N,0);
    float M = static_cast<float>(N - 1);

    for (int n = 0; n < N; n++)
        window[n] = 0.35875 - 0.48829 * cosf((2.0f * PI * n) / M) +
                  0.14128 * cosf((4.0f * PI * n) / M) -
                  0.01168 * cosf((6.0f * PI * n) / M);
}


void draw_fft(fftw_complex* f, int N)
{
    int h, w;
    getmaxyx(win_wav, h, w);

    int nfft = N / 2 + 1;     // r2c 有效频点数

    werase(win_wav);
    box(win_wav, 0, 0);

    for (int i = 1; i < nfft && i < w - 1; i++)
    {
        double mag = f[i][0] * f[i][0] + f[i][1] * f[i][1];

        // dB 幅度（简单保护）
        // print_log("%lf ", 10.0 * log10(mag));
        mag = (mag <= 1e-12) ? -50.0 : 10.0 * log10(mag);


        // 映射到窗口高度
        int y_top = (int)((-(mag - 35)) * (h - 2) / 50.0);
        if (y_top < 0)       y_top = 0;
        if (y_top > h - 2)   y_top = h - 2;

        for (int y = h - 2; y >= y_top; y--)
        {
            mvwaddch(win_wav, y, i, '*');
        }
    }
    // print_log("\n");
    wrefresh(win_wav);
}

void fft(struct AudioBlock &bk)
{
    int h, w;
    getmaxyx(win_wav, h, w);

    int N = (w - 2) * 2;            // FFT 大小 = 窗口宽度 - 2
    if (N <= 0) return;

    double *in = (double*)fftw_alloc_real(sizeof(double) * N);
    fftw_complex *out = (fftw_complex*)fftw_malloc(sizeof(fftw_complex) * (N / 2 + 1));

    // 输入数据（单声道）
    for (int i = 0; i < N; i++)
    {
        in[i] = (double)bk.data[i] / 32768.0;
    }

    fftw_plan p = fftw_plan_dft_r2c_1d(N, in, out, FFTW_ESTIMATE);

    fftw_execute(p);

    draw_fft(out, N);

    fftw_destroy_plan(p);
    fftw_free(in);
    fftw_free(out);
}

void fft(struct LFloatBlock &bk)
{
    int h, w;
    getmaxyx(win_wav, h, w);

    int N = (w - 2) * 2;            // FFT 大小 = 窗口宽度 - 2
    if (N <= 0) return;

    double *in = (double*)fftw_alloc_real(sizeof(double) * N);
    fftw_complex *out = (fftw_complex*)fftw_malloc(sizeof(fftw_complex) * (N / 2 + 1));

    if (last_N != N)
    {
        window_init(N);
    }

    // 输入数据（单声道）
    for (int i = 0; i < N; i++)
    {
        // double win = 0.54 - 0.46 * cos(2.0 * PI * i / (N - 1));
        in[i] = bk.data[i] * window[i];
    }

    fftw_plan p = fftw_plan_dft_r2c_1d(N, in, out, FFTW_ESTIMATE);

    fftw_execute(p);

    draw_fft(out, N);

    fftw_destroy_plan(p);
    fftw_free(in);
    fftw_free(out);
}

/* ----------------u16 to lf-------------------- */

void u16_to_lf(struct AudioBlock &in, struct LFloatBlock &out)
{
    for (int i = 0; i < in.frames; i++)
    {
        out.data[i] = (double)in.data[i] / 32768.0;
    }
    out.frames = in.frames;
}

/* --------------- agc ------------------ */

#define AGC_WINDOW 512
float agc_buffer[AGC_WINDOW];
int agc_index = 0;

void agc(struct AudioBlock &bk, struct LFloatBlock &out)
{
    static double gain = 1;
    const double step = 0.01;

    double max = 0.0000001;

    for (int i = 0; i < bk.frames; i++)
    {
        agc_buffer[agc_index] = (double)bk.data[i] / 32768.0;
        agc_index = (agc_index + 1) % AGC_WINDOW;
        for (int j = 0; j < AGC_WINDOW; j++)
        {
            max = max > fabs(agc_buffer[j]) ? max : fabs(agc_buffer[j]);
        }
        gain = 1.0 / max ;
        out.data[i] = agc_buffer[agc_index] * gain;
    }  
    out.frames = bk.frames;
}

inline static float envelope(comp_t x)
{
    float r_abs = std::fabs(x.re);
    float i_abs = std::fabs(x.im);

    if (r_abs > i_abs)
        return r_abs + 0.4 * i_abs;
    else
        return i_abs + 0.4 * r_abs;
}

comp_t agc_buffer_c[AGC_WINDOW];
int agc_index_c = 0;

void agc(struct ComplexBlock &bk, struct ComplexBlock &out)
{
    static float gain = 1;
    const float step = 0.01;

    float max = 0.0000001;

    for (int i = 0; i < bk.frames; i++)
    {
        agc_buffer_c[agc_index_c] = bk.data[i];
        agc_index_c = (agc_index_c + 1) % AGC_WINDOW;
        for (int j = 0; j < AGC_WINDOW; j++)
        {
            max = max > envelope(agc_buffer_c[j]) ? max : envelope(agc_buffer_c[j]);
        }
        gain = 1.0 / max ;
        out.data[i] = {agc_buffer_c[agc_index_c].re * gain, agc_buffer_c[agc_index_c].im * gain};
    }  
    out.frames = bk.frames;
}

/* ----------------ddc----------------- */

#define IF_FREQ 12000

void ddc(struct LFloatBlock &in, struct ComplexBlock &out)
{
    static double phase = 0;
    out.frames = in.frames;

    for (int i = 0; i < in.frames; i++)
    {
        out.data[i].re = in.data[i] * cos(phase);
        out.data[i].im = -1 * in.data[i] * sin(phase);
        phase += 2 * PI * IF_FREQ / RATE;
        if (phase > 2 * PI)
            phase -= 2 * PI;
    }
    
}

/* ------------constellation------------ */

#define CON_POINTS 384
int con_num_points = CON_POINTS < FRAMES_PER_BLOCK ? CON_POINTS : FRAMES_PER_BLOCK;

void draw_con(struct ComplexBlock &in)
{
    if (in.frames == 0)
    {
        return;
    }
    

    int h, w;
    getmaxyx(win_con, h, w);
    werase(win_con);
    box(win_con, 0, 0);

    int num = con_num_points <= in.frames ? con_num_points : in.frames;

    for (int i = 0; i < num; i++)
    {
        int x, y;

        if (in.data[i].re < -1.1)
            x = 1;
        else if (in.data[i].re > 1.1)
            x = w - 2;
        else
            x = (in.data[i].re * 2 + 2.2) * (w - 2) / 4.4 + 1;

        if (in.data[i].im < -1.1)
            y = h - 2;
        else if (in.data[i].im > 1.1)
            y = 1;
        else
            y = h - 1 - (in.data[i].im + 1.1) * (h - 2) / 2.2;

        // print_log("(%.3f,%.3f) ", in.data[i].re, in.data[i].im);
        // print_log("(%d,%d) ", x, y);
        wmove(win_con, y, x);
        wprintw(win_con, "+");
    }
    // print_log("\n");
    wrefresh(win_con);
    
}

/* -----------------LPF----------------- */

// double taps_12k_48k[] = {-1.5614697728945395e-18,-0.0018878784030675888,2.2449135885484886e-18,0.00386247830465436,-4.191196777991858e-18,-0.008242466486990452,\
//                         7.104016524965676e-18,0.015947114676237106,-1.0539921303080265e-17,-0.028676558285951614,1.3975825254014242e-17,0.05071856454014778,\
//                         -1.6888644173807447e-17,-0.09801590442657471,1.8834927363250817e-17,0.3159417510032654,0.5007057785987854,0.3159417510032654,1.8834927363250817e-17,\
//                         -0.09801590442657471,-1.6888644173807447e-17,0.05071856454014778,1.3975825254014242e-17,-0.028676558285951614,-1.0539921303080265e-17,\
//                         0.015947114676237106,7.104016524965676e-18,-0.008242466486990452,-4.191196777991858e-18,0.00386247830465436,2.2449135885484886e-18,\
//                         -0.0018878784030675888,-1.5614697728945395e-18};

double taps_12k_48k[] = {
    0.001211201073601842, -1.657482384352371e-18, -0.0016806741477921605, 2.4443201576602687e-18, 0.0029910728335380554, -3.94808095133701e-18,
    -0.005366719327867031, 6.035150281036905e-18, 0.009096591733396053, -8.520081077665618e-18, -0.014614389277994633, 1.1182078983398044e-17, 
    0.022692443802952766, -1.3784610874894034e-17, -0.03497342765331268, 1.609643344883071e-17, 0.05577968806028366, -1.791212798060911e-17, 
    -0.10115223377943039, 1.907036281791811e-17, 0.3163067400455475, 0.4994193911552429, 0.3163067400455475, 1.907036281791811e-17, -0.10115223377943039, 
    -1.791212798060911e-17, 0.05577968806028366, 1.609643344883071e-17, -0.03497342765331268, -1.3784610874894034e-17, 0.022692443802952766, 1.1182078983398044e-17, 
    -0.014614389277994633, -8.520081077665618e-18, 0.009096591733396053, 6.035150281036905e-18, -0.005366719327867031, -3.94808095133701e-18, 0.0029910728335380554, 
    2.4443201576602687e-18, -0.0016806741477921605, -1.657482384352371e-18, 0.001211201073601842};

double taps_10k_48k[] = {
    0.0008558771223761141,0.0011713290587067604,-0.0004347003123257309,-0.0022162303794175386,-0.0007736302795819938,0.003487595357000828,0.003792312229052186,
    -0.0035177047830075026,-0.008780770935118198,7.095331955714482e-18,0.014107000082731247,0.00912476982921362,-0.016035277396440506,-0.024353675544261932,
    0.009045750834047794,0.043783221393823624,0.014427214860916138,-0.0632917582988739,-0.07147771865129471,0.07780873030424118,0.30532506108283997,
    0.4159052073955536,0.30532506108283997,0.07780873030424118,-0.07147771865129471,-0.0632917582988739,0.014427214860916138,0.043783221393823624,
    0.009045750834047794,-0.024353675544261932,-0.016035277396440506,0.00912476982921362,0.014107000082731247,7.095331955714482e-18,-0.008780770935118198,
    -0.0035177047830075026,0.003792312229052186,0.003487595357000828,-0.0007736302795819938,-0.0022162303794175386,-0.0004347003123257309,0.0011713290587067604,0.0008558771223761141
};
#define LPF_TAPS  taps_10k_48k
#define LPF_NTAPS (sizeof(LPF_TAPS) / sizeof(double))

void fir_lpf(const ComplexBlock &in, ComplexBlock &out)
{
    static comp_t history[LPF_NTAPS - 1];
    memset(&out.data, 0, sizeof(out.data));

    out.frames = in.frames;

    for (int n = 0; n < in.frames; n++)
    {
        float acc_re = 0.0f;
        float acc_im = 0.0f;

        for (int k = 0; k < LPF_NTAPS; k++)
        {
            float r,i;

            int idx = n - k;
            if (idx >= 0)
            {
                r = in.data[idx].re;
                i = in.data[idx].im;
            }
            else
            {
                i = history[LPF_NTAPS - 1 + idx].im;
                r = history[LPF_NTAPS - 1 + idx].re;
            }

            double h = LPF_TAPS[k];

            acc_re += r * h;
            acc_im += i * h;
        }

        out.data[n].re = acc_re;
        out.data[n].im = acc_im;
    }

    // 更新历史：拷贝当前块最后 LPF_NTAPS-1 个样本
    if (in.frames >= LPF_NTAPS - 1)
    {
        memcpy(history,
               &in.data[in.frames - (LPF_NTAPS - 1)],
               (LPF_NTAPS - 1) * sizeof(comp_t));
    }
    else
    {
        // 块比 taps 还短（很少见，但要安全）
        memmove(history,
                history + in.frames,
                (LPF_NTAPS - 1 - in.frames) * sizeof(comp_t));

        memcpy(history + (LPF_NTAPS - 1 - in.frames),
               in.data,
               in.frames * sizeof(comp_t));
    }
}

/* ----------------fll----------------- */

#include <algorithm>
comp_t multiply_cc(comp_t &a, comp_t &b);

static float fll_phase = 0, fll_freq = 0;
static float fll_max_freq = 1, fll_min_freq = -1;
static float fll_loop_bw = 0.068;
static float fll_alpha = 0, fll_beta = 0;
static float fll_damping;

std::vector<comp_t> d_taps_lower;
std::vector<comp_t> d_taps_upper;

float sinc(float x)
{
    // TODO: this seems to be numerically problematic for extremely long filters
    // TODO: investigate (-epsilon < x < epsilon)
    const float arg = static_cast<float>(M_PI) * x;
    return x == 0.0f ? 1.0f : std::sin(arg) / arg;
}

void fll_init(float sps, float ro, int fsize, float bw)
{
    fll_loop_bw = bw;

    fll_max_freq = 2 * PI * (2.0f / sps);
    fll_min_freq = -2 * PI * (2.0f / sps);

    fll_damping = sqrtf(2.0f) / 2.0f;
    float denom = (1.0 + 2.0 * fll_damping * fll_loop_bw + fll_loop_bw * fll_loop_bw);
    fll_alpha = (4 * fll_damping * fll_loop_bw) / denom;
    fll_beta = (4 * fll_loop_bw * fll_loop_bw) / denom;

    // fll_alpha = 0;
    // fll_beta = 2 * PI * 4 * bw / sps;

    int M = (int)rintf(fsize / sps);
    float power = 0.0f;

    // Create the baseband filter by adding two sincs together
    std::vector<float> bb_taps;
    bb_taps.reserve(fsize);
    const float half_sps_inv = 2.0f / sps;
    for (size_t i = 0; i < fsize; i++) {
        const float k = -M + i * half_sps_inv;
        const float position = ro * k;
        const float tap = sinc(position - 0.5f) + sinc(position + 0.5f);
        power += tap * tap;

        bb_taps.push_back(tap);
    }

    d_taps_lower.resize(fsize);
    d_taps_upper.resize(fsize);

    // Create the band edge filters by spinning the baseband
    // filter up and down to the right places in frequency.
    // Also, normalize the power in the filters
    using signed_type = std::make_signed<decltype(fsize)>::type;
    const signed_type N = (bb_taps.size() - 1) / 2;
    const float invpower = 1.0f / power;
    const float inv_twice_sps = 0.5f / sps;
    for (decltype(fsize) i = 0; i < fsize; i++) {
        const float tap = bb_taps[i] * invpower;
        const float k = (static_cast<signed_type>(i) - N) * inv_twice_sps;

        const size_t index = fsize - i - 1;
        d_taps_lower[index] = {
            .re = tap * cosf(-2 * PI * (1 + ro) * k),
            .im = tap * sinf(-2 * PI * (1 + ro) * k)};
        d_taps_upper[index] = {
            .re = tap * cosf(2 * PI * (1 + ro) * k),
            .im = tap * sinf(2 * PI * (1 + ro) * k)};
    }
    // std::reverse(d_taps_lower.begin(), d_taps_lower.end());
    // std::reverse(d_taps_upper.begin(), d_taps_upper.end());
}



#define MAX_FILTER_SIZE 100
comp_t up_buffer[MAX_FILTER_SIZE];
int up_idx;
comp_t up_filter(comp_t input)
{
    up_buffer[up_idx] = input;
    // up_buffer[up_idx + d_taps_upper.size()] = input;

    comp_t sum = {0.0f, 0.0f};
    size_t buf_idx = up_idx;
    for (size_t i = 0; i < d_taps_upper.size(); ++i) {
        sum.re += up_buffer[buf_idx].re * d_taps_upper[i].re - up_buffer[buf_idx].im * d_taps_upper[i].im;
        sum.im += up_buffer[buf_idx].re * d_taps_upper[i].im + up_buffer[buf_idx].im * d_taps_upper[i].re;
        buf_idx = (buf_idx == 0) ? d_taps_upper.size() - 1 : buf_idx - 1; // 循环缓冲
    }

    up_idx++;
    if (up_idx >= d_taps_upper.size())
        up_idx = 0;

    return sum;
    
}

comp_t lo_buffer[MAX_FILTER_SIZE];
int lo_idx = 0;
comp_t lo_filter(comp_t input)
{
    lo_buffer[lo_idx] = input;
    // lo_buffer[lo_idx + d_taps_lower.size()] = input;

    comp_t sum = {0.0f, 0.0f};
    size_t buf_idx = lo_idx;
    for (size_t i = 0; i < d_taps_lower.size(); ++i) {
        sum.re += lo_buffer[buf_idx].re * d_taps_lower[i].re - lo_buffer[buf_idx].im * d_taps_lower[i].im;
        sum.im += lo_buffer[buf_idx].re * d_taps_lower[i].im + lo_buffer[buf_idx].im * d_taps_lower[i].re;
        buf_idx = (buf_idx == 0) ? d_taps_lower.size() - 1 : buf_idx - 1; // 循环缓冲
    }

    lo_idx++;
    if (lo_idx >= d_taps_lower.size())
        lo_idx = 0;

    return sum;
    
}

void fll_work(ComplexBlock &in, ComplexBlock &out)
{
    out.frames = in.frames;
    for (int i = 0; i < in.frames; i++)
    {
        comp_t nco_out = {
            .re = cosf(fll_phase),
            .im = sinf(fll_phase)};

        out.data[i] = multiply_cc(in.data[i], nco_out);


        comp_t o_l = up_filter(out.data[i]);
        comp_t o_u = lo_filter(out.data[i]);
        float fll_error = (o_l.im * o_l.im + o_l.re * o_l.re) - (o_u.im * o_u.im + o_u.re * o_u.re);

        // print_log("%f\n", fll_error);

        fll_freq = fll_freq + fll_beta * fll_error;
        fll_phase = fll_phase + fll_freq + fll_alpha * fll_error;

        while (fll_phase > (2 * PI))
            fll_phase -= 2 * PI;
        while (fll_phase < (-2 * PI))
            fll_phase += 2 * PI;

        if (fll_freq > fll_max_freq)
            fll_freq = fll_max_freq;
        else if (fll_freq < fll_min_freq)
            fll_freq = fll_min_freq;

        // print_log("%f, %f, %f\n", fll_freq, fll_phase, fll_error);
    }
}

/* --------------symbol sync----------- */
typedef struct
{
    float phase;
    float freq;

    float kp;
    float ki;
    float integ;
    float leak;      // ← 新增：积分泄漏

    comp_t y_z1;
    comp_t y_z2;

    float err_avg;
    float err_var;

    comp_t hist[32];   
    uint8_t hist_len;

} gardner_ted_t;

static gardner_ted_t st;

void gardner_init(float sps)
{
    memset(&st, 0, sizeof(st));

    st.phase = 0.0f;
    st.freq  = 1.0f / sps;

    st.kp = 2e-4f;
    st.ki = 5e-6f;
    st.leak = 1e-3f;

    st.err_avg = 0.0f;
    st.err_var = 0.0f;

    st.hist_len = 0;
}


static inline comp_t farrow_interp(
    comp_t xm1,
    comp_t x0,
    comp_t x1,
    comp_t x2,
    float mu)
{
    comp_t c1, c2, c3, y;

    c1.re = 0.5f*(x2.re - x1.re - x0.re + xm1.re);
    c1.im = 0.5f*(x2.im - x1.im - x0.im + xm1.im);

    c2.re = 1.5f*x1.re - 0.5f*(x2.re + x0.re + xm1.re);
    c2.im = 1.5f*x1.im - 0.5f*(x2.im + x0.im + xm1.im);

    c3 = x0;

    y.re = (c1.re*mu + c2.re)*mu + c3.re;
    y.im = (c1.im*mu + c2.im)*mu + c3.im;

    return y;
}

// Gardner 需要在符号中心以及 ±T/2 处的采样值。
// 为此我们维护更长的环形历史，并在任意相对索引 t_rel 处进行三次插值。
#define GARDNER_HIST_LEN 32

static inline comp_t hist_get_rel(int rel)
{
    // 最新样本位于写指针的前一位
    int latest = (st.hist_len + GARDNER_HIST_LEN - 1) % GARDNER_HIST_LEN;
    int pos = latest + rel;
    // 处理负索引的环形取模
    while (pos < 0) pos += GARDNER_HIST_LEN;
    while (pos >= GARDNER_HIST_LEN) pos -= GARDNER_HIST_LEN;
    return st.hist[pos];
}

static inline comp_t interp_at(float t_rel)
{
    // t_rel 为相对最新样本的浮点索引（过去为负）
    int k = (int)floorf(t_rel);
    float mu = t_rel - k; // 0 <= mu < 1

    comp_t xm1 = hist_get_rel(k - 1);
    comp_t x0  = hist_get_rel(k);
    comp_t x1  = hist_get_rel(k + 1);
    comp_t x2  = hist_get_rel(k + 2);

    return farrow_interp(xm1, x0, x1, x2, mu);
}
int gardner_process_block(
    ComplexBlock &in,
    ComplexBlock &out)
{
    int out_cnt = 0;

    const float sps = 5.0f;
    const float f0  = 1.0f / sps;
    const float half = 0.5f * sps;            // 半符号 = sps/2 样本
    const int   D    = (int)ceilf(half);      // 延迟 D，确保 late 在历史内（sps=5 → D=3）

    if (in.frames == 0)
    {
        out.frames = 0;
        return 0;
    }
    
    for (int i = 0; i < in.frames; i++)
    {
        /* ---------- 推入历史 ---------- */
        st.hist[st.hist_len] = in.data[i];
        st.hist_len = (st.hist_len + 1) % GARDNER_HIST_LEN;

        /* ---------- NCO ---------- */
        st.phase += st.freq;
        if (st.phase < 1.0f)
            continue;

        float mu = st.phase - 1.0f;  // 本符号触发点距当前样本的超前量（样本）
        st.phase -= 1.0f;

        // 以延迟 D 的符号中心为基准，避免使用“未来”样本
        const float t_mid   = -D - mu;
        const float t_early = t_mid - half;
        const float t_late  = t_mid + half;

        comp_t y_mid   = interp_at(t_mid);
        comp_t y_early = interp_at(t_early);
        comp_t y_late  = interp_at(t_late);

        /* ---------- 正统 Gardner TED ---------- */
        float err =
            (y_early.re - y_late.re) * y_mid.re +
            (y_early.im - y_late.im) * y_mid.im;

        /* ---------- 泄漏积分器 ---------- */
        st.integ = 0.999f * st.integ + st.ki * err;

        /* ---------- 频率更新 ---------- */
        float freq =
            f0 +
            st.integ +
            st.kp * err;

        float df = 0.01f * f0;   // ±1%

        if (freq > f0 + df) freq = f0 + df;
        if (freq < f0 - df) freq = f0 - df;

        st.freq = freq;

        /* ---------- 状态更新 ---------- */
        st.y_z2 = st.y_z1;
        st.y_z1 = y_mid;

        /* ---------- 输出符号中心 ---------- */
        out.data[out_cnt++] = y_mid;
    }

    out.frames = out_cnt;
    return out_cnt;
}



/* --------------multiply--------------- */

void multiply_const(ComplexBlock &in, double a)
{
    for (int i = 0; i < in.frames; i++)
    {
        in.data[i].im *= a;
        in.data[i].re *= a;
    }
    
}

void multiply_const(LFloatBlock &in, double a)
{
    for (int i = 0; i < in.frames; i++)
    {
        in.data[i] *= a;
    }
    
}


inline comp_t multiply_cc(comp_t &a, comp_t &b)
{
    comp_t o;
    o.re = a.re * b.re - a.im * b.im;
    o.im = a.re * b.im + a.im * b.re;

    return o;
}

/* -------------costas loop------------- */

static float costas_phase = 0, costas_freq = 0;
static float costas_max_freq = 1, costas_min_freq = -1;
static float costas_loop_bw = 0.068;
static float costas_alpha = 0, costas_beta = 0;
static float costas_damping;

void costas_init(float bw)
{
    costas_loop_bw = bw;
    costas_damping = sqrtf(2.0f) / 2.0f;
    float denom = (1.0 + 2.0 * costas_damping * costas_loop_bw + costas_loop_bw * costas_loop_bw);
    costas_alpha = (4 * costas_damping * costas_loop_bw) / denom;
    costas_beta = (4 * costas_loop_bw * costas_loop_bw) / denom;
}

void costas_loop(ComplexBlock &in, ComplexBlock &out)
{
    

    out.frames = in.frames;
    for (int i = 0; i < in.frames; i++)
    {
        comp_t nco_out = {
            .re = cosf(costas_phase),
            .im = -sinf(costas_phase)
        };

        out.data[i] = multiply_cc(in.data[i], nco_out);

        float costas_error = out.data[i].im * out.data[i].re;
        costas_error = costas_error > 1 ? 1 : costas_error;
        costas_error = costas_error < -1 ? -1 : costas_error;

        
        costas_freq = costas_freq + costas_beta * costas_error;
        costas_phase = costas_phase + costas_freq + costas_alpha * costas_error;

        while (costas_phase > (2 * PI))
            costas_phase -= 2 * PI;
        while (costas_phase < (-2 * PI))
            costas_phase += 2 * PI;

        if (costas_freq > costas_max_freq)
            costas_freq = costas_max_freq;
        else if (costas_freq < costas_min_freq)
            costas_freq = costas_min_freq;

    }
       
}

/* ---------------c2r-------------------- */

void complex2real(ComplexBlock &in, FloatBlock &out)
{
    for (int i = 0; i < in.frames; i++)
    {
        out.data[i] = in.data[i].re; 
    }
    out.frames = in.frames;
}

/* ----------------delay------------------- */

void delay_1(FloatBlock &in, FloatBlock &out)
{
    static float history = 0;

    out.frames = in.frames;
    if (in.frames <= 0)
        return;
    out.data[0] = history;

    for (int i = 0; i < in.frames - 1; i++)
    {
        out.data[i + 1] = in.data[i];
    }
    history = in.data[in.frames - 1];

}

/* ---------------stream control-------------- */

void stream_fix_out(FloatBlock &in, FloatBlock &out, std::deque<float> &fifo, int onum)
{
    for (int i = 0; i < in.frames; i++)
    {   
        fifo.push_back(in.data[i]);
    }

    if (fifo.size() >= onum)
    {
        out.frames = onum;
        for (int i = 0; i < onum; i++)
        {
            out.data[i] = fifo.front();
            fifo.pop_front();
        }
        
    }
    else
    {
        out.frames = 0;
    }
    
}

void stream_fix_out(ComplexBlock &in, ComplexBlock &out, std::deque<comp_t> &fifo, int onum)
{
    for (int i = 0; i < in.frames; i++)
    {   
        fifo.push_back(in.data[i]);
    }

    if (fifo.size() >= onum)
    {
        out.frames = onum;
        for (int i = 0; i < onum; i++)
        {
            out.data[i] = fifo.front();
            fifo.pop_front();
        }
        
    }
    else
    {
        out.frames = 0;
    }
    
}

/* ---------------viterbi---------------- */
#include "viterbi27.h"

void viterbi(FloatBlock &in, U8Block &out, v27 &vi)
{
    int i, j;
	float current_in[16];
	unsigned char current_in_uchar[16];

    if (in.frames == 0)
    {
        out.frames = 0;
    }
    else 
    {
        out.frames = in.frames / 16;
        for(i=0; i<out.frames; i++)
        {
            for(j=0; j<16; j++)
            {
                current_in[j] = in.data[i*16+j] * 127.5 + 127.5;
                if(current_in[j]<0.0) current_in[j] = 0;
                if(current_in[j]>255.0) current_in[j] = 255;

                current_in_uchar[j] = (unsigned char)(current_in[j]);
            }

            vitfilt27_decode(&vi, current_in_uchar, (unsigned char *)out.data+i, 16);
        }
    }	
}

/* ---------------unpack---------------- */

void unpack_8_bits(U8Block &in, U8Block &out)
{
    for (int i = 0; i < in.frames; i++)
    {
        for (int j = 0; j < 8; j++)
        {
            out.data[i * 8 + j] = in.data[i] & (1 << (7 - j)) ? 1 : 0;
        }
        
    }
    
    out.frames = in.frames * 8;
}

/* ------------------fec------------------ */

extern "C"
{
	#include "ccsds.h"
}



void zmq_tran_tm(unsigned char *data, int len);
void socket_tcp_tran(unsigned char * buf, int len);
void fec_callback(unsigned char *buf, unsigned short len, int16_t byte_corr, void *obj_ptr)
{
    static time_t time_curr;
    static struct tm *tblock_curr;

    time_curr = time(NULL);
    tblock_curr = gmtime(&time_curr);

    print_log("\n**** %02d:%02d:%02d, byte_corr = %d\n", tblock_curr->tm_hour, tblock_curr->tm_min, tblock_curr->tm_sec, byte_corr);
    if (byte_corr != -1)
    {
        // 将本帧数据拼成十六进制字符串（一次性拼好，避免逐字节刷新终端造成卡顿）
        char hexbuf[1024] = {0};
        int pos = 0;
        for (int i = 0; i < len && pos < (int)sizeof(hexbuf) - 3; i++)
        {
            pos += snprintf(hexbuf + pos, sizeof(hexbuf) - pos, "%02X ", buf[i]);
        }

        // 1. 在终端窗口（ncurses日志窗格）中输出解码的十六进制数据包
        print_log("Packet[%d bytes]: %s\n", len, hexbuf);

        // 2. 将时间戳与十六进制数据写入日志文件保存
        FILE *logfp = fopen("packet_log.txt", "a");
        if (logfp)
        {
            fprintf(logfp, "%04d-%02d-%02d %02d:%02d:%02d UTC len=%d byte_corr=%d hex=%s\n",
                    tblock_curr->tm_year + 1900, tblock_curr->tm_mon + 1, tblock_curr->tm_mday,
                    tblock_curr->tm_hour, tblock_curr->tm_min, tblock_curr->tm_sec,
                    len, byte_corr, hexbuf);
            fclose(logfp);
        }

        zmq_tran_tm(buf, len);
        socket_tcp_tran(buf, len);
    }
}

void fec_init(Ccsds &cc)
{
    ccsds_init(&cc, 0x1ACFFC1D, 223, nullptr, fec_callback);

	cc.cfg_using_m = 1;
	cc.cfg_using_convolutional_code = 0;
}

void fec_work(U8Block &in, Ccsds &cc)
{
    if (in.frames == 0)
    {
        return;
    }    
    ccsds_rx_proc(&cc, in.data, in.frames);
	ccsds_pull(&cc);
}

/*****************************************/

void zmq_tran_c(struct ComplexBlock &);
void zmq_tran_c2(struct ComplexBlock &);

std::deque<float> vf1, vf2;
v27 vi1, vi2;
Ccsds cc1, cc2;
void processSignal(AudioBlock &blk)
{
    struct LFloatBlock lfblk;
    struct FloatBlock fb1, fb2;
    struct ComplexBlock cb1, cb2;
    struct FloatBlock fb3, fb4;
    struct U8Block ub1, ub2;
    struct U8Block ub3, ub4;

    // draw_wav(blk);
    // static int cnt;
    // print_log("%d\n", cnt++);

    u16_to_lf(blk, lfblk);
    fft(lfblk);
    ddc(lfblk, cb1);
    multiply_const(cb1, 10);
    fir_lpf(cb1, cb2);
    agc(cb2, cb1);
    fll_work(cb1, cb2);
    // multiply_const(cb2, 2);
    gardner_process_block(cb2, cb1);
    zmq_tran_c2(cb1);
    costas_loop(cb1, cb2);
    zmq_tran_c(cb2);
    draw_con(cb2);
    complex2real(cb2, fb1);
    delay_1(fb1, fb2);
    stream_fix_out(fb1, fb3, vf1, FRAMES_PER_BLOCK);
    stream_fix_out(fb2, fb4, vf2, FRAMES_PER_BLOCK);
    viterbi(fb3, ub1, vi1);
    viterbi(fb4, ub2, vi2);
    unpack_8_bits(ub1, ub3);
    unpack_8_bits(ub2, ub4);
    fec_work(ub3, cc1);
    fec_work(ub4, cc2);

    // zmq_tran_tm(ub4.data, ub4.frames);

    // print_log("%d\n",cb1.frames);




    // static int refresh_cnt = 0;
    // if (++refresh_cnt >= 1000 / 40 / 5)
    // {
    //     refresh_cnt = 0;
    //     // draw_wav(fblk);
    //     fft(fblk);
    // }
    

}

std::deque<comp_t> cf1;
void processIQSignal(ComplexBlock &blk)
{
    struct LFloatBlock lfblk;
    struct FloatBlock fb1, fb2;
    struct ComplexBlock cb1, cb2;
    struct FloatBlock fb3, fb4;
    struct U8Block ub1, ub2;
    struct U8Block ub3, ub4;

    // draw_wav(blk);
    // static int cnt;
    // print_log("%d\n", cnt++);

    // u16_to_lf(blk, lfblk);
    // fft(lfblk);
    // ddc(lfblk, cb1);
    // multiply_const(cb1, 10);
    stream_fix_out(blk, cb2, cf1, FRAMES_PER_BLOCK);
    // multiply_const(blk, 10);
    // fir_lpf(blk, cb2);
    agc(cb2, cb1);
    fll_work(cb1, cb2);
    // multiply_const(cb2, 2);
    gardner_process_block(cb2, cb1);
    zmq_tran_c2(cb1);
    costas_loop(cb1, cb2);
    zmq_tran_c(cb2);
    draw_con(cb2);
    complex2real(cb2, fb1);
    delay_1(fb1, fb2);
    stream_fix_out(fb1, fb3, vf1, FRAMES_PER_BLOCK);
    stream_fix_out(fb2, fb4, vf2, FRAMES_PER_BLOCK);
    viterbi(fb3, ub1, vi1);
    viterbi(fb4, ub2, vi2);
    unpack_8_bits(ub1, ub3);
    unpack_8_bits(ub2, ub4);
    fec_work(ub3, cc1);
    fec_work(ub4, cc2);

    // zmq_tran_tm(ub4.data, ub4.frames);

    // print_log("%d\n",cb1.frames);




    // static int refresh_cnt = 0;
    // if (++refresh_cnt >= 1000 / 40 / 5)
    // {
    //     refresh_cnt = 0;
    //     // draw_wav(fblk);
    //     fft(fblk);
    // }
    

}

void zmq_init();
void socket_tcp_init();
void main_init()
{
    socket_tcp_init();
    gui_init();
    zmq_init();
    gardner_init(5);
    costas_init(0.068);
    vitfilt27_init(&vi1);
    vitfilt27_init(&vi2);
    fec_init(cc1);
    fec_init(cc2);
    fll_init(5, 0.35, 100, 0.01);
}

/************************** ZMQ source *******************/

#include <stdio.h>
#include <assert.h>
#include <zmq.h>
#include <string.h>

void *context;
void *subscriber;
void *ctx_t;
void *sock_t;
void *ctx_t2;
void *sock_t2;
float zmq_tbuf[FRAMES_PER_BLOCK * 2 * 2];

void *ctx_tm;
void *sock_tm;
unsigned char tm_buf[2048];
const unsigned char msghead[10] = {0x07, 0x06, 0x0A, 0x00, 0x00, 0x00, 0x00, 0xDF, 0x01, 0x00};

void zmq_init()
{
int rc = 0;
#if (ZMQ_SOURCE == 1)
    // 1. Create the ZeroMQ context
    context = zmq_ctx_new();

    // 2. Create the subscriber socket
    subscriber = zmq_socket(context, ZMQ_SUB);

    // 3. Connect to the publisher's endpoint
    rc = zmq_connect(subscriber, "tcp://localhost:59000");
    assert(rc == 0);

    // 4. Subscribe to a topic (empty string means subscribe to everything)
    rc = zmq_setsockopt(subscriber, ZMQ_SUBSCRIBE, "", 0);
    assert(rc == 0);
#endif
#if (ZMQ_IF_OUT >= 1)
    ctx_t = zmq_ctx_new();
    sock_t = zmq_socket(ctx_t, ZMQ_PUB);
    rc = zmq_bind(sock_t, "tcp://0.0.0.0:59001");
    if (rc != 0) {
        perror("zmq_bind");
        print_log("zmq error: %s\n", zmq_strerror(errno));
        exit(1);
    }
#endif
#if (ZMQ_IF_OUT >= 2)
    ctx_t2 = zmq_ctx_new();
    sock_t2 = zmq_socket(ctx_t2, ZMQ_PUB);
    rc = zmq_bind(sock_t2, "tcp://0.0.0.0:59002");
    if (rc != 0) {
        perror("zmq_bind");
        print_log("zmq error: %s\n", zmq_strerror(errno));
        exit(1);
    }
#endif
    ctx_tm = zmq_ctx_new();
    sock_tm = zmq_socket(ctx_tm, ZMQ_PUB);
    rc = zmq_bind(sock_tm, "tcp://0.0.0.0:5555");
    if (rc != 0) {
        perror("zmq_bind");
        print_log("zmq error: %s\n", zmq_strerror(errno));
        exit(1);
    }
}

void zmq_close()
{
    // 6. Clean up
#if (ZMQ_SOURCE == 1)
    zmq_close(subscriber);
    zmq_ctx_destroy(context);
#endif
#if (ZMQ_IF_OUT >= 1)
    zmq_close(sock_t);
    zmq_ctx_term(ctx_t);
#endif
#if (ZMQ_IF_OUT >= 2)
    zmq_close(sock_t2);
    zmq_ctx_term(ctx_t2);
#endif
    zmq_close(sock_tm);
    zmq_ctx_term(ctx_tm);
}


void zmq_main() {
#if (ZMQ_SOURCE == 1) 

    // 5. Receive messages indefinitely
    while(running.load()) {
        zmq_msg_t msg;
        zmq_msg_init(&msg);

        int bytes = zmq_msg_recv(&msg, subscriber, 0);
        if (bytes < 0) {
            perror("zmq_msg_recv");
            zmq_msg_close(&msg);
            break;
        }

        int16_t *samples = (int16_t *)zmq_msg_data(&msg);
        int nsamp = bytes / sizeof(int16_t);
        int nblock = nsamp / FRAMES_PER_BLOCK;

        // print_log("recv %d bytes = %d samples = %d blocks\n", bytes, nsamp, nblock);

        for (int i = 0; i < nblock; i++)
        {
            AudioBlock blk;
            blk.frames = FRAMES_PER_BLOCK;
            memcpy(&blk.data, samples + i * FRAMES_PER_BLOCK, FRAMES_PER_BLOCK * sizeof(short));
            recordBuffer.push(blk);
        }
        
        zmq_msg_close(&msg);
    }
#endif
}

void zmq_tran_c(struct ComplexBlock &in)
{
#if (ZMQ_IF_OUT >= 1)
    for (int k = 0; k < in.frames; k++) {
            zmq_tbuf[k * 2] = (float)in.data[k].re;
            zmq_tbuf[k * 2 + 1] = (float)in.data[k].im;
            // zmq_tbuf[k++] = 0;
            // zmq_tbuf[k++] = 0;
        }

        // 一次发送 N 个 complex
        zmq_send(sock_t,
                 zmq_tbuf,
                 in.frames * 2 * sizeof(float),
                 0);
#endif
}

void zmq_tran_c2(struct ComplexBlock &in)
{
#if (ZMQ_IF_OUT >= 2)
    for (int k = 0; k < in.frames; k++) {
            zmq_tbuf[k * 2] = (float)in.data[k].re;
            zmq_tbuf[k * 2 + 1] = (float)in.data[k].im;
            // zmq_tbuf[k++] = 0;
            // zmq_tbuf[k++] = 0;
        }

        // 一次发送 N 个 complex
        zmq_send(sock_t2,
                 zmq_tbuf,
                 in.frames * 2 * sizeof(float),
                 0);
#endif
}

void zmq_tran_tm(unsigned char *data, int len)
{
    if (len <= 0)
        return;

    memcpy(tm_buf, msghead, sizeof(msghead));
    unsigned int ulen = len;
    tm_buf[4 + 0] = (ulen & 0xFF000000U) >> 24;
    tm_buf[4 + 1] = (ulen & 0x00FF0000U) >> 16;
    tm_buf[4 + 2] = (ulen & 0x0000FF00U) >> 8;
    tm_buf[4 + 3] = (ulen & 0x000000FFU) >> 0;

    for (int k = 0; k < len; k++) {
            tm_buf[k + sizeof(msghead)] = data[k];
        }

        zmq_send(sock_tm,
                 tm_buf,
                 len + sizeof(msghead),
                 0);
}

/***********************socket tcp*************************/

#ifndef _WIN32

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#include <vector>

#ifdef _WIN32
static SOCKET server_fd = INVALID_SOCKET;
#else
static int server_fd = -1;
#endif

static std::vector<
#ifdef _WIN32
    SOCKET
#else
    int
#endif
> clients;

static std::mutex clients_mutex;

void socket_tcp_init()
{
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        print_log ("WSAStartup failed\n");
        exit(1);
    }
#endif

    server_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#ifdef _WIN32
    if (server_fd == INVALID_SOCKET)
#else
    if (server_fd < 0)
#endif
    {
        perror("socket");
        exit(1);
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR,
               (char*)&opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PIC_PORT);

    if (bind(server_fd, (sockaddr*)&addr, sizeof(addr)) < 0)
    {
#ifdef _WIN32
        print_log ("bind failed: %d\n", WSAGetLastError());
        closesocket(server_fd);
        WSACleanup();
#else
        perror("bind");
        close(server_fd);
#endif
        exit(1);
    }

    if (listen(server_fd, 10) < 0)
    {
#ifdef _WIN32
        print_log ("listen failed: %d\n", WSAGetLastError());
        closesocket(server_fd);
        WSACleanup();
#else
        perror("listen");
        close(server_fd);
#endif
        exit(1);
    }

    print_log ("TCP server listening on port %d \n", PIC_PORT);
}


void socket_tcp_tran(unsigned char* data, int len)
{
    std::lock_guard<std::mutex> lock(clients_mutex);

    for (auto it = clients.begin(); it != clients.end(); )
    {
#ifdef _WIN32
        int ret = send(*it, (const char*)data, len, 0);
        if (ret == SOCKET_ERROR)
#else
        int ret = send(*it, data, len, 0);
        if (ret <= 0)
#endif
        {
            close(*it);
            it = clients.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void socket_tcp_close()
{
#ifdef _WIN32
    if (server_fd != INVALID_SOCKET)
    {
        closesocket(server_fd);
        WSACleanup();
    }
#else
    if (server_fd >= 0)
    {
        close(server_fd);
    }
#endif
}


void socket_tcp_main()
{
    while (running.load())
    {
#ifdef _WIN32
        SOCKET cfd = accept(server_fd, nullptr, nullptr);
        if (cfd != INVALID_SOCKET)
#else
        int cfd = accept(server_fd, nullptr, nullptr);
        if (cfd >= 0) 
#endif
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            clients.push_back(cfd);
        }

    }
    
}
/**********************************************************/

// 录音线程

#ifdef _WIN32



void captureThread()
{
    HWAVEIN hWaveIn = nullptr;

    WAVEFORMATEX wfx = {};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = CHANNELS;
    wfx.nSamplesPerSec = RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = CHANNELS * 2;
    wfx.nAvgBytesPerSec = RATE * wfx.nBlockAlign;

    // 先打开设备，再准备缓冲
    MMRESULT mmr = waveInOpen(&hWaveIn, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    if (mmr != MMSYSERR_NOERROR)
    {
        print_log("waveInOpen failed: %u\n", (unsigned)mmr);
        return;
    }

    constexpr int NUM_BUFFERS = 4;
    AudioBlock blocks[NUM_BUFFERS];
    WAVEHDR headers[NUM_BUFFERS] = {};

    for (int i = 0; i < NUM_BUFFERS; ++i) {
        headers[i].lpData = (LPSTR)blocks[i].data;
        headers[i].dwBufferLength = FRAMES_PER_BLOCK * wfx.nBlockAlign;
        headers[i].dwFlags = 0;
        headers[i].dwLoops = 0;
        waveInPrepareHeader(hWaveIn, &headers[i], sizeof(WAVEHDR));
        waveInAddBuffer(hWaveIn, &headers[i], sizeof(WAVEHDR));
    }

    waveInStart(hWaveIn);

    while (running.load())
    {
        for (int i = 0; i < NUM_BUFFERS; ++i)
        {
            if (headers[i].dwFlags & WHDR_DONE)
            {
                // 使用设备报告的字节数换算帧数，异常时回退为固定块大小
                int frames = (int)(headers[i].dwBytesRecorded / wfx.nBlockAlign);
                if (frames <= 0 || frames > FRAMES_PER_BLOCK)
                    frames = FRAMES_PER_BLOCK;

                blocks[i].frames = frames;
                recordBuffer.push(blocks[i]);

                // 清除完成标记并重新投递缓冲
                headers[i].dwFlags &= ~WHDR_DONE;
                waveInAddBuffer(hWaveIn, &headers[i], sizeof(WAVEHDR));
            }
        }
        Sleep(1); // 可优化为事件或回调，减少CPU占用
    }

    waveInStop(hWaveIn);
    waveInReset(hWaveIn);
    for (int i = 0; i < NUM_BUFFERS; ++i)
        waveInUnprepareHeader(hWaveIn, &headers[i], sizeof(WAVEHDR));
    waveInClose(hWaveIn);
}

#else
void captureThread()
{
    snd_pcm_t *capture_handle;
    snd_pcm_hw_params_t *hw_params;
    int err;

    if ((err = snd_pcm_open(&capture_handle, PCM_DEVICE, SND_PCM_STREAM_CAPTURE, 0)) < 0)
    {
        std::cerr << "无法打开录音设备: " << snd_strerror(err) << std::endl;
        return;
    }

    snd_pcm_hw_params_alloca(&hw_params);
    snd_pcm_hw_params_any(capture_handle, hw_params);
    snd_pcm_hw_params_set_access(capture_handle, hw_params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(capture_handle, hw_params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(capture_handle, hw_params, CHANNELS);

    unsigned int rate = RATE;
    snd_pcm_hw_params_set_rate_near(capture_handle, hw_params, &rate, 0);

    snd_pcm_uframes_t period_size = FRAMES_PER_BLOCK;
    snd_pcm_uframes_t buffer_size = period_size * 4;
    snd_pcm_hw_params_set_period_size_near(capture_handle, hw_params, &period_size, 0);
    snd_pcm_hw_params_set_buffer_size_near(capture_handle, hw_params, &buffer_size);

    snd_pcm_hw_params(capture_handle, hw_params);
    snd_pcm_prepare(capture_handle);

    while (running.load())
    {
        AudioBlock blk;
        err = snd_pcm_readi(capture_handle, blk.data, FRAMES_PER_BLOCK);
        if (err == -EPIPE)
        {
            snd_pcm_recover(capture_handle, err, 1);
            continue;
        }
        else if (err < 0)
        {
            std::cerr << "录音错误: " << snd_strerror(err) << std::endl;
            break;
        }
        blk.frames = err;
        recordBuffer.push(blk);
    }

    snd_pcm_close(capture_handle);
}
#endif

/*******************************udp skyroof************************************/

void udp_main()
{
    
#ifdef _WIN32
    SOCKET sockfd;
#else
    int sockfd;
#endif
    struct sockaddr_in servaddr, cliaddr;

    sockfd = socket(AF_INET, SOCK_DGRAM, 0);
#ifdef _WIN32
    if (sockfd == INVALID_SOCKET)
#else
    if (sockfd < 0)
#endif
    {
        perror("socket creation failed");
        exit(EXIT_FAILURE);
    }

    memset(&servaddr, 0, sizeof(servaddr));
    memset(&cliaddr, 0, sizeof(cliaddr));

    servaddr.sin_family = AF_INET;
    servaddr.sin_addr.s_addr = htonl(INADDR_ANY);
    servaddr.sin_port = htons(cfg.udpport);

    if (bind(sockfd, (const struct sockaddr *)&servaddr, sizeof(servaddr)) < 0)
    {
        perror("bind failed");
    #ifdef _WIN32
        closesocket(sockfd);
    #else
        close(sockfd);
    #endif
        exit(EXIT_FAILURE);
    }

    print_log("UDP server listening on port %d \n", cfg.udpport);

    // 增大内核接收缓冲，减少系统级丢包（实际值可能被系统上限裁剪）
    {
        int rcvbuf = 64 * 1024 * 1024;
        setsockopt(sockfd, SOL_SOCKET, SO_RCVBUF,
#ifdef _WIN32
                   (const char *)&rcvbuf,
#else
                   (const void *)&rcvbuf,
#endif
                   sizeof(rcvbuf));

        int actual = 0;
        socklen_t optlen = sizeof(actual);
        if (getsockopt(sockfd, SOL_SOCKET, SO_RCVBUF, (char *)&actual, &optlen) == 0)
        {
            print_log("UDP SO_RCVBUF=%d bytes (~%.1f MB)\n", actual, actual / (1024.0 * 1024.0));
        }
    }

    // 给recvfrom加超时，便于退出
    {
#ifdef _WIN32
        DWORD timeout_ms = 200;
        setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
#else
        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 200 * 1000;
        setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    while (running.load())
    {
        ComplexBlock* blk = udpBuffer.acquireWriteBlock();

        int n = recvfrom(sockfd,
                        (char*)blk->data,
                        sizeof(blk->data),
                        0,
                        nullptr,
                        nullptr);

        if (n > 0)
        {
            if ((n % (int)sizeof(comp_t)) != 0)
            {
                // 尾部不对齐，丢掉多余字节
                n -= (n % (int)sizeof(comp_t));
            }

            int frames = n / (int)sizeof(comp_t);
            if (frames > (int)(FRAMES_PER_BLOCK * CHANNELS))
                frames = (int)(FRAMES_PER_BLOCK * CHANNELS);

            blk->frames = frames;
            if (frames != (int)(FRAMES_PER_BLOCK * CHANNELS))
                udpBuffer.shortBlocks.fetch_add(1, std::memory_order_relaxed);

            udpBuffer.commitWrite();
        }
        else
        {
#ifdef _WIN32
            int e = WSAGetLastError();
            if (e == WSAETIMEDOUT)
                continue;
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
#endif
        }
    }

#ifdef _WIN32
    closesocket(sockfd);
#else
    close(sockfd);
#endif
}

/***************************************************************************/

void u16cpy(void *dst, void *rec)
{
    uint8_t *_dst = (uint8_t *)dst;
    uint8_t *_rec = (uint8_t *)rec;

    _dst[0] = _rec[1];
    _dst[1] = _rec[0];
}

// 处理线程
void processThread()
{
    using clock = std::chrono::steady_clock;
    auto lastUdpStats = clock::now();

    while (running.load())
    {
        if (cfg.source == 2)
        {
            ComplexBlock blk;
            if (udpBuffer.pop(blk))
            {
                processIQSignal(blk); // 信号处理

                auto now = clock::now();
                if (now - lastUdpStats >= std::chrono::seconds(5))
                {
                    lastUdpStats = now;
                    unsigned long long pushed = udpBuffer.pushedBlocks.load(std::memory_order_relaxed);
                    unsigned long long overwritten = udpBuffer.overwrittenBlocks.load(std::memory_order_relaxed);
                    unsigned long long shortBlocks = udpBuffer.shortBlocks.load(std::memory_order_relaxed);
                    float dropRate = (pushed == 0) ? 0.0f : (100.0f * (float)overwritten / (float)pushed);

                    int fill = udpBuffer.fillLevel();
                    int cap = udpBuffer.size - 1;
                    print_log("UDP: fill=%d/%d, pushed=%llu, overwritten=%llu (%.2f%%), short=%llu\n",
                              fill, cap, pushed, overwritten, dropRate, shortBlocks);
                }
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        else
        {
            AudioBlock blk;
            AudioBlock blkr;
            if (recordBuffer.pop(blk))
            {
                processSignal(blk); // 信号处理
            }
            else
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
}

void default_config()
{
    cfg.source = 0;
    cfg.udpport = 7355;
}

void read_config()
{
    FILE *fp = fopen("Config.txt", "r");
    if (fp == nullptr)
    {
        print_log("Config.txt open error, use default config\n");
        default_config();
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), fp))
    {
        if (line[0] == '\n')
            continue;
        if (line[0] == '#')
        {
            break;
        }
        

        char key[128], value[128];
        if (sscanf(line, "%127[^=]=%127s", key, value) == 2)
        {
            if (strcmp(key, "Source") == 0)
            {
                cfg.source = atoi(value);
                print_log("Config: Source = %d\n", cfg.source);
            }
            else if (strcmp(key, "UDPport") == 0)
            {
                cfg.udpport = atoi(value);
                print_log("Config: UDPPort = %d\n", cfg.udpport);
            }
            else
            {
                print_log("Unknown config key: %s\n", key);
            }
        }
        else
        {
            print_log("Invalid config line: %s\n", line);
        }
    }


}


int main()
{
    printf("\033[8;40;100");  // 40 行，120 列
    fflush(stdout);

    std::signal(SIGINT, [](int)
                { running.store(false); });

    main_init();
    print_log("start running\n");

    read_config();

    if (cfg.source == 1)
    {
        std::thread tZMQ(zmq_main);
        tZMQ.detach();
    }
    else if (cfg.source == 2)
    {
        std::thread tUDP(udp_main);
        tUDP.detach();
    }
    else
    {
        std::thread tCapture(captureThread);
        tCapture.detach();
    }

    std::thread tProcess(processThread);
    std::thread tTCP(socket_tcp_main);

    tTCP.detach();
    tProcess.join();
    

    endwin();
    zmq_close();
    socket_tcp_close();
    return 0;
}