/*
 * Copyright (C) 2012 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <errno.h>
#include <cstdlib>
#include <string.h>
#include <hardware/camera_common.h>
#include <hardware/hardware.h>

#include <pthread.h>

//#define LOG_NDEBUG 0

#define ATRACE_TAG (ATRACE_TAG_CAMERA | ATRACE_TAG_HAL)
#include <cutils/trace.h>
#include <cutils/properties.h>

#define LOG_TAG "CameraReversing"
#include <cutils/log.h>

class __DEBUG_CLASS__
{
    const char* _func;
    public:
        __DEBUG_CLASS__(int line, const char* func):_func(func)
        {
            ALOGD("Entering %s at line %d", _func, line);
        }

        ~__DEBUG_CLASS__()
        {
            ALOGD("Exiting %s", _func);
        }
};

#define log_func_entry         __DEBUG_CLASS__ __debug_obj__(__LINE__, __func__)
#define log_func_line(fmt,...) ALOGD("%s at %d: " fmt, __func__, __LINE__, ## __VA_ARGS__)

#include "stockcamera.h"
#include "CameraHAL.h"

#include <dlfcn.h>

/*
 * This file serves as the entry point to the HAL.  It contains the module
 * structure and functions used by the framework to load and interface to this
 * HAL, as well as the handles to the individual camera devices.
 */

namespace default_camera_hal {

libstockcamera camera_mrvl;
pthread_mutex_t camera_mutex = PTHREAD_MUTEX_INITIALIZER;

extern "C" {

static int camera_get_number_of_cameras()
{
    // The stock HAL re-probes the sensors on every call; a second probe on N
    // reports a wrong count and crashes, so ask it once and cache the answer.
    static int cached = -1;
    pthread_mutex_lock(&camera_mutex);
    if (cached < 0 && camera_mrvl.camera_get_number_of_cameras) {
        cached = camera_mrvl.camera_get_number_of_cameras();
        ALOGI("%s: stock HAL reports %d camera(s)", __func__, cached);
    }
    int res = cached < 0 ? 0 : cached;
    pthread_mutex_unlock(&camera_mutex);
    return res;
}

static int camera_get_camera_info(int id, struct camera_info* info)
{
    if (!camera_mrvl.camera_get_camera_info || !info)
        return -EINVAL;
    // The stock (API 1.0) HAL only fills facing/orientation; clear the rest for N.
    memset(info, 0, sizeof(*info));
    int res = camera_mrvl.camera_get_camera_info(id, info);
    info->device_version = CAMERA_DEVICE_API_VERSION_1_0;
    ALOGI("%s: id %d facing %d orientation %d -> %d", __func__, id, info->facing,
          info->orientation, res);
    return res;
}

// Video recording. The stock HAL only records in metadata mode (its plain mode hands out buffers
// the HIDL camera layer does not know), and the Pie encoder path cannot take the metadata. So the
// stock HAL stays in metadata mode, and every frame is copied to a normal buffer here. Frame layout
// and metadata from the stock camera_hal (G361FXXU1AOL1): eType, ?, vaddr, ..., width, height,
// stride, slice height at 28, 32, 36, 40.
#define VIDEO_BUFFERS 6
#define VIDEO_META_SIZE 48

struct video_context {
    camera_device_t *dev;
    camera_device_ops_t stock;
    int (*stock_close)(hw_device_t *);
    camera_data_timestamp_callback data_ts;
    camera_request_memory get_memory;
    void *user;
    bool planar;
    bool swap_uv;
    camera_memory_t *pool;
    size_t frame_size;
    bool busy[VIDEO_BUFFERS];
    pthread_mutex_t lock;
};

static video_context video_contexts[2] = {
    { NULL, {}, NULL, NULL, NULL, NULL, false, false, NULL, 0, {}, PTHREAD_MUTEX_INITIALIZER },
    { NULL, {}, NULL, NULL, NULL, NULL, false, false, NULL, 0, {}, PTHREAD_MUTEX_INITIALIZER },
};

static video_context *video_find(const camera_device_t *dev)
{
    for (size_t i = 0; i < 2; i++)
        if (video_contexts[i].dev == dev)
            return &video_contexts[i];
    return NULL;
}

static video_context *video_find_user(void *user)
{
    for (size_t i = 0; i < 2; i++)
        if (video_contexts[i].dev && video_contexts[i].user == user)
            return &video_contexts[i];
    return NULL;
}

// Copies one frame without padding. NV21 becomes NV12 (what OMX calls YUV420SemiPlanar).
static void video_copy(const video_context *c, uint8_t *dst, const uint8_t *src, int w, int h,
        int stride, int slice)
{
    for (int y = 0; y < h; y++)
        memcpy(dst + y * w, src + y * stride, w);
    uint8_t *duv = dst + w * h;
    const uint8_t *suv = src + stride * slice;
    if (c->planar) {
        for (int p = 0; p < 2; p++) {
            for (int y = 0; y < h / 2; y++)
                memcpy(duv + y * (w / 2), suv + y * (stride / 2), w / 2);
            duv += (w / 2) * (h / 2);
            suv += (stride / 2) * (slice / 2);
        }
        return;
    }
    for (int y = 0; y < h / 2; y++) {
        uint8_t *d = duv + y * w;
        memcpy(d, suv + y * stride, w);
        if (c->swap_uv) {
            for (int x = 0; x + 1 < w; x += 2) {
                uint8_t t = d[x];
                d[x] = d[x + 1];
                d[x + 1] = t;
            }
        }
    }
}

static void video_data_ts(int64_t timestamp, int32_t msg_type, const camera_memory_t *data,
        unsigned index, void *user)
{
    video_context *c = video_find_user(user);
    if (!c)
        return;
    if (!data || !data->data || data->size < VIDEO_META_SIZE)
        return;
    const int32_t *md = (const int32_t *)data->data;
    const uint8_t *src = (const uint8_t *)(uintptr_t)md[2];
    int w = md[7], h = md[8], stride = md[9], slice = md[10];
    int slot = -1;
    if (md[0] == 0 && src && w > 0 && h > 0 && w <= 4096 && h <= 4096 && stride >= w && slice >= h
            && stride <= 8192 && slice <= 8192) {
        size_t size = (size_t)w * h * 3 / 2;
        pthread_mutex_lock(&c->lock);
        if (c->pool && c->frame_size != size) {
            bool used = false;
            for (int i = 0; i < VIDEO_BUFFERS; i++)
                used |= c->busy[i];
            if (!used) {
                c->pool->release(c->pool);
                c->pool = NULL;
            }
        }
        if (!c->pool && c->get_memory) {
            c->pool = c->get_memory(-1, size, VIDEO_BUFFERS, user);
            c->frame_size = size;
            memset(c->busy, 0, sizeof(c->busy));
        }
        if (c->pool && c->pool->data && c->frame_size == size) {
            for (int i = 0; i < VIDEO_BUFFERS && slot < 0; i++)
                if (!c->busy[i])
                    slot = i;
            if (slot >= 0)
                c->busy[slot] = true;
        }
        camera_memory_t *pool = c->pool;
        pthread_mutex_unlock(&c->lock);
        if (slot >= 0)
            video_copy(c, (uint8_t *)pool->data + slot * size, src, w, h, stride, slice);
    } else {
        ALOGE("%s: unexpected video metadata (type %d, %dx%d, %d/%d)", __func__, md[0], w, h,
              stride, slice);
    }
    (void)index;
    // The stock buffer goes straight back.
    c->stock.release_recording_frame(c->dev, data->data);
    if (slot >= 0)
        c->data_ts(timestamp, msg_type, c->pool, slot, user);
}

static void video_set_callbacks(struct camera_device *dev, camera_notify_callback notify_cb,
        camera_data_callback data_cb, camera_data_timestamp_callback data_cb_timestamp,
        camera_request_memory get_memory, void *user)
{
    video_context *c = video_find(dev);
    if (!c)
        return;
    c->data_ts = data_cb_timestamp;
    c->get_memory = get_memory;
    c->user = user;
    c->stock.set_callbacks(dev, notify_cb, data_cb, data_cb_timestamp ? video_data_ts : NULL,
                           get_memory, user);
}

static int video_store_meta_data(struct camera_device *dev, int enable)
{
    (void)dev;
    // Only plain frames for the framework.
    return enable ? -ENOSYS : 0;
}

static int video_start_recording(struct camera_device *dev)
{
    video_context *c = video_find(dev);
    if (!c)
        return -EINVAL;
    char *params = c->stock.get_parameters ? c->stock.get_parameters(dev) : NULL;
    c->planar = params && strstr(params, "video-frame-format=yuv420p");
    c->swap_uv = !c->planar;
    if (params) {
        if (c->stock.put_parameters)
            c->stock.put_parameters(dev, params);
        else
            free(params);
    }
    ALOGI("%s: %s frames", __func__, c->planar ? "planar" : "semi-planar");
    c->stock.store_meta_data_in_buffers(dev, 1);
    return c->stock.start_recording(dev);
}

static void video_release_frame(struct camera_device *dev, const void *opaque)
{
    video_context *c = video_find(dev);
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    const uint8_t *base = c->pool ? (const uint8_t *)c->pool->data : NULL;
    const uint8_t *p = (const uint8_t *)opaque;
    if (base && p >= base && p < base + c->frame_size * VIDEO_BUFFERS)
        c->busy[(p - base) / c->frame_size] = false;
    pthread_mutex_unlock(&c->lock);
}

static int video_close(hw_device_t *hwdev)
{
    video_context *c = video_find((camera_device_t *)hwdev);
    if (!c)
        return -EINVAL;
    int res = c->stock_close(hwdev);
    pthread_mutex_lock(&c->lock);
    if (c->pool)
        c->pool->release(c->pool);
    c->pool = NULL;
    c->dev = NULL;
    c->user = NULL;
    pthread_mutex_unlock(&c->lock);
    return res;
}

static void video_wrap(camera_device_t *dev)
{
    // The stock HAL allocates the ops table and frees it on close: patch it in place.
    camera_device_ops_t *ops = (camera_device_ops_t *)dev->ops;
    video_context *c = video_find(NULL);
    if (!c || !ops || !ops->set_callbacks || !ops->store_meta_data_in_buffers
            || !ops->start_recording || !ops->release_recording_frame)
        return;
    c->stock = *ops;
    c->stock_close = dev->common.close;
    c->data_ts = NULL;
    c->get_memory = NULL;
    c->user = NULL;
    c->pool = NULL;
    c->dev = dev;
    ops->set_callbacks = video_set_callbacks;
    ops->store_meta_data_in_buffers = video_store_meta_data;
    ops->start_recording = video_start_recording;
    ops->release_recording_frame = video_release_frame;
    dev->common.close = video_close;
}

static int camera_device_open(const hw_module_t* mod, const char* name, hw_device_t** dev)
{
    (void)mod;
    if (!camera_mrvl.camera_open_dev || !camera_mrvl.HMI)
        return -EINVAL;
    // Hand the stock HAL its own module so its internal checks match.
    int res = camera_mrvl.camera_open_dev(&camera_mrvl.HMI->common, name, dev);
    ALOGI("%s: camera %s -> %d", __func__, name, res);
    if (res == 0 && dev && *dev)
        video_wrap((camera_device_t *)*dev);
    return res;
}

static hw_module_methods_t gCameraModuleMethods = {
    open : camera_device_open
};

camera_module_t HAL_MODULE_INFO_SYM __attribute__ ((visibility("default"))) = {
    common : {
        tag                : HARDWARE_MODULE_TAG,
        module_api_version : CAMERA_MODULE_API_VERSION_1_0,
        hal_api_version    : HARDWARE_HAL_API_VERSION,
        id                 : CAMERA_HARDWARE_MODULE_ID,
        name               : "Default Camera HAL",
        author             : "Nemirtingas",
        methods            : &gCameraModuleMethods,
        dso                : NULL,
        reserved           : {0},
    },
    get_number_of_cameras : camera_get_number_of_cameras,
    get_camera_info       : camera_get_camera_info,
    set_callbacks         : NULL,
    get_vendor_tag_ops    : NULL,
    open_legacy           : NULL,
    set_torch_mode        : NULL,
    init                  : NULL,
    reserved              : {0},
};
} // extern "C"

} // namespace default_camera_hal
