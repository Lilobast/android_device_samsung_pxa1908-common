/*
 * Copyright (C) 2026 The coreprimevelte LineageOS port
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

/*
 * Sensors of the SM-G361F: K2HH accelerometer (kernel drivers/sensors/k2hh.c, REL events, +-4 g in
 * 16 bits) and GP2A002 proximity sensor (drivers/sensors/gp2a002.c, ABS_DISTANCE 0 near / 1 far).
 * Replaces the stock sensors.mrvl.so.
 */

#define _GNU_SOURCE
#define LOG_TAG "sensors_mrvl"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <hardware/sensors.h>
#include <log/log.h>

#define ACCEL_SCALE (GRAVITY_EARTH / 8192.0f)
#define PROXIMITY_FAR 8.0f
#define MAX_INPUT_DEVICES 16
#define MAX_PENDING 32

enum { ACCEL, PROXIMITY, NUM_SENSORS };

/* same names and handles as the stock HAL */
static const struct sensor_t sensor_list[NUM_SENSORS] = {
    {
        .name = "K2HH Acceleration",
        .vendor = "STM",
        .version = 1,
        .handle = 0,
        .type = SENSOR_TYPE_ACCELEROMETER,
        .maxRange = 4 * GRAVITY_EARTH,
        .resolution = ACCEL_SCALE,
        .power = 0.13f,
        .minDelay = 10000,
        .stringType = SENSOR_STRING_TYPE_ACCELEROMETER,
        .requiredPermission = "",
        .maxDelay = 200000,
        .flags = SENSOR_FLAG_CONTINUOUS_MODE,
    },
    {
        .name = "GP2A002 Proximity Sensor",
        .vendor = "SHARP",
        .version = 1,
        .handle = 3,
        .type = SENSOR_TYPE_PROXIMITY,
        .maxRange = PROXIMITY_FAR,
        .resolution = PROXIMITY_FAR,
        .power = 0.75f,
        .stringType = SENSOR_STRING_TYPE_PROXIMITY,
        .requiredPermission = "",
        .flags = SENSOR_FLAG_ON_CHANGE_MODE | SENSOR_FLAG_WAKE_UP,
    },
};

static const char *const input_names[NUM_SENSORS] = { "accelerometer_sensor", "proximity_sensor" };

struct sensors_context {
    struct sensors_poll_device_1 device; /* must be first */
    pthread_mutex_t lock;
    int fd[NUM_SENSORS];
    int num[NUM_SENSORS]; /* /dev/input/eventN */
    int enabled[NUM_SENSORS];
    int wake[2]; /* pipe: pending events were added */
    sensors_event_t pending[MAX_PENDING];
    int num_pending;
    /* accelerometer frame being read */
    int32_t axis[3];
    uint32_t time_hi, time_lo;
    float distance;
};

static int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int find_sensor(int handle)
{
    for (int i = 0; i < NUM_SENSORS; i++)
        if (sensor_list[i].handle == handle)
            return i;
    return -1;
}

static void open_inputs(struct sensors_context *c)
{
    for (int n = 0; n < MAX_INPUT_DEVICES; n++) {
        char path[32], name[80] = "";
        snprintf(path, sizeof(path), "/dev/input/event%d", n);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        int s;
        for (s = 0; s < NUM_SENSORS; s++)
            if (c->fd[s] < 0 && !strcmp(name, input_names[s]))
                break;
        if (s == NUM_SENSORS) {
            close(fd);
            continue;
        }
        c->fd[s] = fd;
        c->num[s] = n;
    }
    for (int s = 0; s < NUM_SENSORS; s++)
        if (c->fd[s] < 0)
            ALOGE("input device %s not found", input_names[s]);
}

static int write_attr(const struct sensors_context *c, int s, const char *attr, int64_t value)
{
    char path[64], buf[24];
    snprintf(path, sizeof(path), "/sys/class/input/event%d/device/%s", c->num[s], attr);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        int err = -errno;
        ALOGE("cannot open %s: %s", path, strerror(errno));
        return err;
    }
    int len = snprintf(buf, sizeof(buf), "%lld", (long long)value);
    int res = write(fd, buf, len) == len ? 0 : -errno;
    if (res)
        ALOGE("cannot write %s to %s: %s", buf, path, strerror(-res));
    close(fd);
    return res;
}

/* lock held */
static void add_pending(struct sensors_context *c, const sensors_event_t *ev)
{
    if (c->num_pending == MAX_PENDING) {
        ALOGW("pending events full");
        return;
    }
    c->pending[c->num_pending++] = *ev;
    char b = 0;
    if (write(c->wake[1], &b, 1) < 0 && errno != EAGAIN)
        ALOGE("wake: %s", strerror(errno));
}

static void proximity_event(const struct sensors_context *c, sensors_event_t *ev)
{
    memset(ev, 0, sizeof(*ev));
    ev->version = sizeof(*ev);
    ev->sensor = sensor_list[PROXIMITY].handle;
    ev->type = SENSOR_TYPE_PROXIMITY;
    ev->timestamp = now_ns();
    ev->distance = c->distance;
}

static int hal_activate(struct sensors_poll_device_t *dev, int handle, int enabled)
{
    struct sensors_context *c = (struct sensors_context *)dev;
    int s = find_sensor(handle);
    if (s < 0)
        return -EINVAL;
    if (c->fd[s] < 0)
        return -ENODEV;
    enabled = !!enabled;

    pthread_mutex_lock(&c->lock);
    int res = 0;
    if (c->enabled[s] != enabled) {
        res = write_attr(c, s, "enable", enabled);
        if (!res) {
            c->enabled[s] = enabled;
            if (enabled && s == PROXIMITY) {
                /* the input layer drops an unchanged value: report the current state once */
                struct input_absinfo abs;
                sensors_event_t ev;
                if (ioctl(c->fd[s], EVIOCGABS(ABS_DISTANCE), &abs) >= 0)
                    c->distance = abs.value ? PROXIMITY_FAR : 0;
                proximity_event(c, &ev);
                add_pending(c, &ev);
            }
        }
    }
    pthread_mutex_unlock(&c->lock);
    return res;
}

static int hal_batch(struct sensors_poll_device_1 *dev, int handle, int flags, int64_t period_ns,
        int64_t max_latency_ns)
{
    struct sensors_context *c = (struct sensors_context *)dev;
    int s = find_sensor(handle);
    (void)flags;
    (void)max_latency_ns;
    if (s < 0)
        return -EINVAL;
    if (s != ACCEL)
        return 0;
    if (c->fd[s] < 0)
        return -ENODEV;
    if (period_ns < sensor_list[s].minDelay * 1000LL)
        period_ns = sensor_list[s].minDelay * 1000LL;
    if (period_ns > sensor_list[s].maxDelay * 1000LL)
        period_ns = sensor_list[s].maxDelay * 1000LL;
    pthread_mutex_lock(&c->lock);
    int res = write_attr(c, s, "poll_delay", period_ns);
    pthread_mutex_unlock(&c->lock);
    return res;
}

static int hal_set_delay(struct sensors_poll_device_t *dev, int handle, int64_t period_ns)
{
    return hal_batch((struct sensors_poll_device_1 *)dev, handle, 0, period_ns, 0);
}

static int hal_flush(struct sensors_poll_device_1 *dev, int handle)
{
    struct sensors_context *c = (struct sensors_context *)dev;
    int s = find_sensor(handle);
    int res = -EINVAL;
    if (s < 0)
        return res;
    pthread_mutex_lock(&c->lock);
    if (c->enabled[s]) {
        sensors_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.version = META_DATA_VERSION;
        ev.type = SENSOR_TYPE_META_DATA;
        ev.meta_data.what = META_DATA_FLUSH_COMPLETE;
        ev.meta_data.sensor = handle;
        add_pending(c, &ev);
        res = 0;
    }
    pthread_mutex_unlock(&c->lock);
    return res;
}

/* returns 1 when the input event completed a sensor event */
static int handle_input(struct sensors_context *c, int s, const struct input_event *in,
        sensors_event_t *ev)
{
    if (s == PROXIMITY) {
        if (in->type != EV_ABS || in->code != ABS_DISTANCE)
            return 0;
        c->distance = in->value ? PROXIMITY_FAR : 0;
        proximity_event(c, ev);
        return 1;
    }
    if (in->type == EV_REL) {
        switch (in->code) {
            case REL_X: c->axis[0] = in->value; break;
            case REL_Y: c->axis[1] = in->value; break;
            case REL_Z: c->axis[2] = in->value; break;
            case REL_DIAL: c->time_hi = (uint32_t)in->value; break;
            case REL_MISC: c->time_lo = (uint32_t)in->value; break;
        }
        return 0;
    }
    if (in->type != EV_SYN || in->code != SYN_REPORT)
        return 0;
    int64_t t = ((int64_t)c->time_hi << 32) | c->time_lo;
    memset(ev, 0, sizeof(*ev));
    ev->version = sizeof(*ev);
    ev->sensor = sensor_list[ACCEL].handle;
    ev->type = SENSOR_TYPE_ACCELEROMETER;
    ev->timestamp = t ? t : now_ns();
    ev->acceleration.x = c->axis[0] * ACCEL_SCALE;
    ev->acceleration.y = c->axis[1] * ACCEL_SCALE;
    ev->acceleration.z = c->axis[2] * ACCEL_SCALE;
    ev->acceleration.status = SENSOR_STATUS_ACCURACY_HIGH;
    /* the input layer drops relative events with the value 0: an axis not sent is 0 */
    memset(c->axis, 0, sizeof(c->axis));
    c->time_hi = c->time_lo = 0;
    return 1;
}

static int hal_poll(struct sensors_poll_device_t *dev, sensors_event_t *data, int count)
{
    struct sensors_context *c = (struct sensors_context *)dev;
    struct pollfd fds[NUM_SENSORS + 1];
    int n = 0;

    if (count < 1)
        return -EINVAL;
    while (!n) {
        for (int s = 0; s < NUM_SENSORS; s++) {
            fds[s].fd = c->fd[s]; /* poll() skips negative fds */
            fds[s].events = POLLIN;
            fds[s].revents = 0;
        }
        fds[NUM_SENSORS].fd = c->wake[0];
        fds[NUM_SENSORS].events = POLLIN;
        fds[NUM_SENSORS].revents = 0;
        if (poll(fds, NUM_SENSORS + 1, -1) < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }

        pthread_mutex_lock(&c->lock);
        /* samples first, so that a flush completes after them */
        for (int s = 0; s < NUM_SENSORS; s++) {
            struct input_event in;
            if (!(fds[s].revents & POLLIN))
                continue;
            while (n < count && read(c->fd[s], &in, sizeof(in)) == (ssize_t)sizeof(in)) {
                if (handle_input(c, s, &in, &data[n]) && c->enabled[s])
                    n++;
            }
        }
        int k = 0;
        while (k < c->num_pending && n < count)
            data[n++] = c->pending[k++];
        c->num_pending -= k;
        memmove(c->pending, c->pending + k, c->num_pending * sizeof(c->pending[0]));
        if (!c->num_pending) {
            char buf[16];
            while (read(c->wake[0], buf, sizeof(buf)) > 0)
                ;
        }
        pthread_mutex_unlock(&c->lock);
    }
    return n;
}

static int hal_close(struct hw_device_t *dev)
{
    struct sensors_context *c = (struct sensors_context *)dev;
    for (int s = 0; s < NUM_SENSORS; s++) {
        if (c->enabled[s])
            write_attr(c, s, "enable", 0);
        if (c->fd[s] >= 0)
            close(c->fd[s]);
    }
    close(c->wake[0]);
    close(c->wake[1]);
    pthread_mutex_destroy(&c->lock);
    free(c);
    return 0;
}

static int hal_open(const struct hw_module_t *module, const char *id, struct hw_device_t **device)
{
    if (strcmp(id, SENSORS_HARDWARE_POLL))
        return -EINVAL;
    struct sensors_context *c = calloc(1, sizeof(*c));
    if (!c)
        return -ENOMEM;
    if (pipe2(c->wake, O_NONBLOCK | O_CLOEXEC) < 0) {
        int err = -errno;
        free(c);
        return err;
    }
    pthread_mutex_init(&c->lock, NULL);
    for (int s = 0; s < NUM_SENSORS; s++)
        c->fd[s] = -1;
    c->distance = PROXIMITY_FAR;
    open_inputs(c);
    /* a restarted HAL process starts with everything off */
    for (int s = 0; s < NUM_SENSORS; s++)
        if (c->fd[s] >= 0)
            write_attr(c, s, "enable", 0);

    c->device.common.tag = HARDWARE_DEVICE_TAG;
    c->device.common.version = SENSORS_DEVICE_API_VERSION_1_3;
    c->device.common.module = (struct hw_module_t *)module;
    c->device.common.close = hal_close;
    c->device.activate = hal_activate;
    c->device.setDelay = hal_set_delay;
    c->device.poll = hal_poll;
    c->device.batch = hal_batch;
    c->device.flush = hal_flush;
    *device = &c->device.common;
    return 0;
}

static int hal_get_list(struct sensors_module_t *module, struct sensor_t const **list)
{
    (void)module;
    *list = sensor_list;
    return NUM_SENSORS;
}

static struct hw_module_methods_t hal_methods = {
    .open = hal_open,
};

struct sensors_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .version_major = 1,
        .version_minor = 0,
        .id = SENSORS_HARDWARE_MODULE_ID,
        .name = "SM-G361F sensors",
        .author = "coreprimevelte LineageOS port",
        .methods = &hal_methods,
    },
    .get_sensors_list = hal_get_list,
};
