/*
 * input-rtlsdr.cpp
 * RTLSDR-specific routines
 *
 * Copyright (c) 2015-2021 Tomasz Lemiech <szpajder@gmail.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#include "input-rtlsdr.h"  // rtlsdr_dev_data_t
#include <assert.h>
#include <chrono>
#include <thread>
#include <limits.h>  // SCHAR_MAX
#include <rtl-sdr.h>
#include <stdint.h>  // uint32_t
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>  // FIXME: get rid of this
#include <iostream>
#include <libconfig.h++>    // Setting
#include "input-common.h"   // input_t, sample_format_t, input_state_t, MODULE_EXPORT
#include "input-helpers.h"  // circbuffer_append
#include "rtl_airband.h"    // do_exit, fft_size, debug_print, XCALLOC, error()

using namespace std;

static void rtlsdr_callback(unsigned char* buf, uint32_t len, void* ctx) {
    if (do_exit)
        return;
    input_t* input = (input_t*)ctx;
    if (!len)
        return;
    circbuffer_append(input, buf, (size_t)len);
    if (input->reconnect) {
        auto* d = static_cast<rtlsdr_dev_data_t*>(input->dev_data);
        if (++d->callbacks == 1) {
            input->state = INPUT_RUNNING;
            log(LOG_NOTICE, "RTLSDR #%d receiving IQ\n", d->index);
        }
    }
}

/* based on librtlsdr-keenerd, (c) Kyle Keen */
static bool rtlsdr_nearest_gain(rtlsdr_dev_t* dev, int target_gain, int* nearest) {
    assert(nearest != NULL);
    int i, r, err1, err2, count;
    int* gains;
    r = rtlsdr_set_tuner_gain_mode(dev, 1);
    if (r < 0) {
        return false;
    }
    count = rtlsdr_get_tuner_gains(dev, NULL);
    if (count <= 0) {
        return false;
    }
    gains = (int*)XCALLOC(count, sizeof(int));
    count = rtlsdr_get_tuner_gains(dev, gains);
    if (count <= 0) {
        free(gains);
        return false;
    }
    *nearest = gains[0];
    for (i = 0; i < count; i++) {
        err1 = abs(target_gain - *nearest);
        err2 = abs(target_gain - gains[i]);
        if (err2 < err1) {
            *nearest = gains[i];
        }
    }
    free(gains);
    return true;
}

static int rtlsdr_find_device_by_serial(char const* const s) {
    char vendor[256] = {0}, product[256] = {0}, serial[256] = {0};
    int count = rtlsdr_get_device_count();
    if (count < 1) {
        return -1;
    }
    for (int i = 0; i < count; i++) {
        if (rtlsdr_get_device_usb_strings(i, vendor, product, serial) != 0)
            continue;
        if (strcmp(s, serial) != 0) {
            continue;
        }
        return i;
    }
    return -1;
}

static int open_receiver(input_t* const input) {
    rtlsdr_dev_data_t* dev_data = (rtlsdr_dev_data_t*)input->dev_data;
    if (dev_data->serial != NULL) {
        dev_data->index = rtlsdr_find_device_by_serial(dev_data->serial);
        if (dev_data->index < 0) {
            log(LOG_WARNING, "RTLSDR serial %s not found\n", dev_data->serial);
            return -1;
        }
    }

    dev_data->dev = NULL;
    if (rtlsdr_open(&dev_data->dev, dev_data->index) != 0 || !dev_data->dev) {
        dev_data->dev = NULL;
        log(LOG_ERR, "Failed to open rtlsdr device #%d.\n", dev_data->index);
        return -1;
    }

    rtlsdr_dev_t* rtl = dev_data->dev;
    if (dev_data->serial) {
        char actual[256] = {};
        if (rtlsdr_get_usb_strings(rtl, nullptr, nullptr, actual) != 0 || strcmp(actual, dev_data->serial) != 0)
            return -1;  // USB enumeration changed between lookup and open.
    }
    int r = rtlsdr_set_sample_rate(rtl, input->sample_rate);
    if (r < 0) {
        log(LOG_ERR, "Failed to set sample rate for device #%d. Error %d.\n", dev_data->index, r);
        return -1;
    }

    r = rtlsdr_set_center_freq(rtl, input->centerfreq);
    if (r < 0) {
        log(LOG_ERR, "Failed to set center freq for device #%d. Error %d.\n", dev_data->index, r);
        return -1;
    }

    r = rtlsdr_set_freq_correction(rtl, dev_data->correction);
    if (r < 0 && r != -2) {
        log(LOG_ERR, "Failed to set freq correction for device #%d. Error %d.\n", dev_data->index, r);
    }

    // Fitipower FC0012 gain needs to be initialized to its lowest value before setting it to the desired value
    if (rtlsdr_get_tuner_type(rtl) == RTLSDR_TUNER_FC0012) {
        int initialGain = 0;
        if (rtlsdr_nearest_gain(rtl, -99, &initialGain) != true) {
            log(LOG_ERR, "Failed to read supported gain list for device #%d\n", dev_data->index);
            return -1;
        }

        r = rtlsdr_set_tuner_gain(rtl, initialGain);
        if (r < 0) {
            log(LOG_ERR, "Failed to initialize gain for device #%d: error %d\n", dev_data->index, r);
            return -1;
        }
    }

    int ngain = 0;
    if (rtlsdr_nearest_gain(rtl, dev_data->gain, &ngain) != true) {
        log(LOG_ERR, "Failed to read supported gain list for device #%d\n", dev_data->index);
        return -1;
    }
    r = rtlsdr_set_tuner_gain_mode(rtl, 1);
    r |= rtlsdr_set_tuner_gain(rtl, ngain);
    if (r < 0) {
        log(LOG_ERR, "Failed to set gain to %0.2f for device #%d: error %d\n", (float)ngain / 10.f, dev_data->index, r);
        return -1;
    } else {
        log(LOG_INFO, "Device #%d: gain set to %0.2f dB\n", dev_data->index, (float)rtlsdr_get_tuner_gain(rtl) / 10.f);
    }

    r = rtlsdr_set_agc_mode(rtl, 0);
    if (r < 0) {
        log(LOG_ERR, "Failed to disable AGC for device #%d. Error %d.\n", dev_data->index, r);
    }
    if (rtlsdr_reset_buffer(rtl) < 0)
        return -1;
    log(LOG_INFO, "RTLSDR device %d initialized\n", dev_data->index);
    return 0;
}

static void close_receiver(rtlsdr_dev_data_t* d) {
    if (d->dev)
        rtlsdr_close(d->dev);
    d->dev = nullptr;
}

int rtlsdr_init(input_t* input) {
    if (input->reconnect || open_receiver(input) == 0)
        return 0;
    close_receiver(static_cast<rtlsdr_dev_data_t*>(input->dev_data));
    return -1;
}

// Only the RX thread opens/closes the handle. Cancellation must run on
// another thread because read_async blocks even when no IQ arrives.
static void receive_with_retry(input_t* input, rtlsdr_dev_data_t* d) {
    using namespace std::chrono;
    unsigned attempts = 0;
    auto stopping = [input] { return do_exit || input->stop_requested.load(); };
    while (!stopping()) {
        input->state = INPUT_RETRYING;
        d->callbacks = 0;
        d->retune_failed = false;
        if (open_receiver(input) == 0 && !stopping()) {
            pthread_mutex_lock(&input->buffer_lock);
            input->bufs = input->bufe = 0;
            pthread_mutex_unlock(&input->buffer_lock);
            std::atomic<bool> done{false};
            try {
                std::thread watchdog([&] {
                    auto last = steady_clock::now();
                    unsigned seen = 0;
                    while (!done) {
                        std::this_thread::sleep_for(milliseconds(100));
                        if (done)
                            break;
                        unsigned current = d->callbacks;
                        if (current != seen) {
                            last = steady_clock::now();
                            seen = current;
                        }
                        if (stopping() || d->retune_failed || (d->timeout && steady_clock::now() - last >= seconds(d->timeout))) {
                            if (rtlsdr_cancel_async(d->dev) == 0)
                                break;
                        }
                    }
                });
                rtlsdr_read_async(d->dev, rtlsdr_callback, input, d->bufcnt, RTLSDR_BUFSIZE);
                done = true;
                watchdog.join();
            } catch (const std::system_error& e) {
                log(LOG_ERR, "RTLSDR watchdog: %s\n", e.what());
            }
        }
        {
            std::lock_guard<std::mutex> guard(d->lock);
            input->state = INPUT_RETRYING;
            close_receiver(d);
        }
        if (stopping())
            break;
        if (d->callbacks)
            attempts = 0;
        if (d->max_attempts && attempts >= static_cast<unsigned>(d->max_attempts)) {
            log(LOG_ERR, "RTLSDR #%d retry limit reached\n", d->index);
            input->state = INPUT_FAILED;
            return;
        }
        log(LOG_WARNING, "RTLSDR #%d (%s) offline; retry %u in %d s\n", d->index, d->serial ? d->serial : "index", ++attempts, d->interval);
        auto deadline = steady_clock::now() + seconds(d->interval);
        while (!stopping() && steady_clock::now() < deadline)
            std::this_thread::sleep_for(milliseconds(100));
    }
}

void* rtlsdr_rx_thread(void* ctx) {
    input_t* input = (input_t*)ctx;
    rtlsdr_dev_data_t* dev_data = (rtlsdr_dev_data_t*)input->dev_data;
    if (input->reconnect) {
        receive_with_retry(input, dev_data);
        return nullptr;
    }
    assert(dev_data->dev != NULL);

    input->state = INPUT_RUNNING;
    if (rtlsdr_read_async(dev_data->dev, rtlsdr_callback, ctx, dev_data->bufcnt, RTLSDR_BUFSIZE) < 0) {
        log(LOG_ERR, "RTLSDR device #%d: async read failed, disabling\n", dev_data->index);
        input->state = INPUT_FAILED;
    }
    return 0;
}

int rtlsdr_stop(input_t* const input) {
    rtlsdr_dev_data_t* dev_data = (rtlsdr_dev_data_t*)input->dev_data;
    assert(dev_data->dev != NULL);

    if (rtlsdr_cancel_async(dev_data->dev) < 0) {
        return -1;
    }
    return rtlsdr_close(dev_data->dev);
}

int rtlsdr_set_centerfreq(input_t* const input, int const centerfreq) {
    rtlsdr_dev_data_t* dev_data = (rtlsdr_dev_data_t*)input->dev_data;
    std::lock_guard<std::mutex> guard(dev_data->lock);
    if (input->state != INPUT_RUNNING)
        return -1;
    assert(dev_data->dev != NULL);

    int r = rtlsdr_set_center_freq(dev_data->dev, centerfreq);
    if (r < 0) {
        log(LOG_ERR, "Failed to set centerfreq for RTLSDR device #%d: error %d\n", dev_data->index, r);
        dev_data->retune_failed = true;
        return -1;
    }
    if (input->reconnect)
        input->centerfreq = centerfreq;
    return 0;
}

int rtlsdr_parse_config(input_t* const input, libconfig::Setting& cfg) {
    rtlsdr_dev_data_t* dev_data = (rtlsdr_dev_data_t*)input->dev_data;
    auto& root = cfg.getParent().getParent();
    input->reconnect = true;
    dev_data->interval = 10;
    dev_data->max_attempts = 0;
    dev_data->timeout = 5;
    for (auto* settings : {&root, &cfg}) {
        if (settings->exists("auto_reconnect"))
            input->reconnect = (bool)(*settings)["auto_reconnect"];
        if (settings->exists("reconnect_interval"))
            dev_data->interval = (int)(*settings)["reconnect_interval"];
        if (settings->exists("reconnect_max_attempts"))
            dev_data->max_attempts = (int)(*settings)["reconnect_max_attempts"];
        if (settings->exists("sample_timeout"))
            dev_data->timeout = (int)(*settings)["sample_timeout"];
    }
    if (dev_data->interval < 1 || dev_data->max_attempts < 0 || dev_data->timeout < 0) {
        cerr << "RTLSDR: reconnect_interval must be positive, reconnect_max_attempts and sample_timeout nonnegative\n";
        return -1;
    }
    if (cfg.exists("serial")) {
        dev_data->serial = strdup(cfg["serial"]);
    } else if (cfg.exists("index")) {
        dev_data->index = (int)cfg["index"];
        if (dev_data->index < 0)
            return -1;
        if (input->reconnect)
            cerr << "RTLSDR: USB indices may change on reconnect; use a unique serial for each receiver.\n";
    } else {
        cerr << "RTLSDR configuration error: no index and no serial number given\n";
        error();
    }
    if (cfg.exists("gain")) {
        if (cfg["gain"].getType() == libconfig::Setting::TypeInt) {  // backward compatibility
            dev_data->gain = (int)cfg["gain"] * 10;
        } else if (cfg["gain"].getType() == libconfig::Setting::TypeFloat) {
            dev_data->gain = (int)((float)cfg["gain"] * 10.0f);
        }
    } else {
        cerr << "RTLSDR configuration error: gain is not configured\n";
        error();
    }
    if (cfg.exists("correction")) {
        dev_data->correction = (int)cfg["correction"];
    }
    if (cfg.exists("buffers")) {
        dev_data->bufcnt = (int)(cfg["buffers"]);
        if (dev_data->bufcnt < 1) {
            cerr << "RTLSDR configuration error: buffers must be greater than 0\n";
            error();
        }
    }
    return 0;
}

MODULE_EXPORT input_t* rtlsdr_input_new() {
    rtlsdr_dev_data_t* dev_data = new rtlsdr_dev_data_t();
    dev_data->index = -1;  // invalid default receiver index
    dev_data->gain = -1;   // invalid default gain value
    dev_data->bufcnt = RTLSDR_DEFAULT_LIBUSB_BUFFER_COUNT;
    /*	return &( input_t ){
                    .dev_data = dev_data,
                    .state = INPUT_UNKNOWN,
                    .sfmt = SFMT_U8,
                    .sample_rate = RTLSDR_DEFAULT_SAMPLE_RATE,
                    .parse_config = &rtlsdr_parse_config,
                    .init = &rtlsdr_init,
                    .run_rx_thread = &rtlsdr_rx_thread,
                    .set_centerfreq = &rtlsdr_set_centerfreq,
                    .stop = &rtlsdr_stop
            }; */
    input_t* input = new input_t();
    input->dev_data = dev_data;
    input->state = INPUT_UNKNOWN;
    input->sfmt = SFMT_U8;
    input->fullscale = (float)SCHAR_MAX - 0.5f;
    input->bytes_per_sample = sizeof(unsigned char);
    input->sample_rate = RTLSDR_DEFAULT_SAMPLE_RATE;
    input->parse_config = &rtlsdr_parse_config;
    input->init = &rtlsdr_init;
    input->run_rx_thread = &rtlsdr_rx_thread;
    input->set_centerfreq = &rtlsdr_set_centerfreq;
    input->stop = &rtlsdr_stop;
    return input;
}
