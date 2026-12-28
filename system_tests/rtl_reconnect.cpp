// Standalone fake librtlsdr test. From src/ with generated config.h on the include path:
// g++ -std=c++11 ../system_tests/rtl_reconnect.cpp input-rtlsdr.cpp input-common.cpp -pthread -lconfig++ -ldl
#include "../src/input-common.h"
#include <rtl-sdr.h>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

extern "C" input_t* rtlsdr_input_new();
volatile int do_exit = 0;
void log(int, const char*, ...) {}
void error() { abort(); }
void* xcalloc(size_t n, size_t s, const char*, int, const char*) { return calloc(n, s); }
void circbuffer_append(input_t*, unsigned char*, size_t) {}

struct rtlsdr_dev {
    std::atomic<bool> cancel{false};
    std::atomic<int> reads{0}, samples{0};
};
static rtlsdr_dev radios[2];
static std::atomic<bool> present{false};
uint32_t rtlsdr_get_device_count() { return present ? 2 : 1; }
int rtlsdr_get_device_usb_strings(uint32_t i, char*, char*, char* s) {
    strcpy(s, i ? "B" : "A");
    return 0;
}
int rtlsdr_get_usb_strings(rtlsdr_dev_t* d, char*, char*, char* s) {
    return rtlsdr_get_device_usb_strings(d - radios, nullptr, nullptr, s);
}
int rtlsdr_open(rtlsdr_dev_t** d, uint32_t i) {
    assert(i < 2);
    *d = &radios[i];
    (*d)->cancel = false;
    return 0;
}
int rtlsdr_close(rtlsdr_dev_t*) { return 0; }
int rtlsdr_set_center_freq(rtlsdr_dev_t*, uint32_t) { return 0; }
int rtlsdr_set_sample_rate(rtlsdr_dev_t*, uint32_t) { return 0; }
int rtlsdr_set_freq_correction(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_set_tuner_gain_mode(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_set_tuner_gain(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_get_tuner_gain(rtlsdr_dev_t*) { return 0; }
int rtlsdr_get_tuner_gains(rtlsdr_dev_t*, int* g) {
    if (g) *g = 0;
    return 1;
}
rtlsdr_tuner rtlsdr_get_tuner_type(rtlsdr_dev_t*) { return RTLSDR_TUNER_R820T; }
int rtlsdr_set_agc_mode(rtlsdr_dev_t*, int) { return 0; }
int rtlsdr_reset_buffer(rtlsdr_dev_t*) { return 0; }
int rtlsdr_cancel_async(rtlsdr_dev_t* d) {
    d->cancel = true;
    return 0;
}
int rtlsdr_read_async(rtlsdr_dev_t* d, rtlsdr_read_async_cb_t cb, void* ctx, uint32_t, uint32_t) {
    int run = ++d->reads;
    unsigned char iq[2] = {};
    while (!d->cancel) {
        if (d == &radios[1] && run == 1 && d->samples > 0)
            return -1;  // USB loss
        if (d != &radios[1] || run != 2) {  // second open stalls until cancelled
            cb(iq, sizeof(iq), ctx);
            ++d->samples;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return 0;
}

int main() {
    libconfig::Config cfg;
    cfg.readString("reconnect_interval=1; sample_timeout=1; devices=({serial=\"A\";gain=0;},{serial=\"B\";gain=0;});");
    input_t* inputs[2];
    for (int i = 0; i < 2; ++i) {
        inputs[i] = rtlsdr_input_new();
        assert(input_parse_config(inputs[i], cfg.lookup("devices")[i]) == 0);
        assert(input_init(inputs[i]) == 0);
        assert(input_start(inputs[i]) == 0);
    }
    for (int i = 0; i < 100 && inputs[1]->state != INPUT_RETRYING; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(inputs[1]->state == INPUT_RETRYING);
    present = true;
    for (int i = 0; i < 800 && radios[1].samples < 3; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(radios[1].reads == 3 && inputs[1]->state == INPUT_RUNNING);
    assert(radios[0].reads == 1 && radios[0].samples > 100);
    present = false;
    libconfig::Config offline;
    offline.readString("devices=({serial=\"B\";gain=0;reconnect_interval=1;reconnect_max_attempts=1;},"
                       "{serial=\"B\";gain=0;reconnect_interval=60;});");
    for (int i = 0; i < 2; ++i) {
        auto* missing = rtlsdr_input_new();
        assert(input_parse_config(missing, offline.lookup("devices")[i]) == 0);
        assert(input_init(missing) == 0 && input_start(missing) == 0);
        auto expected = i == 0 ? INPUT_FAILED : INPUT_RETRYING;
        for (int j = 0; j < 300 && missing->state != expected; ++j)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        assert(missing->state == expected);
        assert(input_stop(missing) == 0);
    }
    do_exit = 1;
    for (auto* input : inputs)
        assert(input_stop(input) == 0);
}
