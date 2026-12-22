/*
 * Copyright (c) 2026 netcorelink
 *
 * Distributed under the BSD 3-Clause License. See LICENSE for details.
 */

#include "internal_logger.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum
{
    LOG_ERROR = 0,
    LOG_INFO = 1,
    LOG_DEBUG = 2
};

static int g_log_level = LOG_DEBUG;
static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_day_dir[512];
static char g_day_stamp[16];
static int g_ready = 0;
static FILE* g_files[LOG_DEBUG + 1];

static void close_files_locked(void)
{
    for (int i = 0; i <= LOG_DEBUG; ++i)
    {
        if (g_files[i])
            fclose(g_files[i]);
        g_files[i] = NULL;
    }
}

#if defined(__APPLE__)
#define CHTTPX_LOG_FALLBACK_BASE "/tmp/libchttpx"
#else
#define CHTTPX_LOG_PRIMARY_BASE "/var/log/libchttpx"
#define CHTTPX_LOG_FALLBACK_BASE "/tmp/libchttpx"
#endif

/**
 * Create one directory if missing.
 */
static int ensure_dir(const char* path, mode_t mode)
{
    if (mkdir(path, mode) == 0 || errno == EEXIST)
        return 0;

    return -1;
}

/**
 * Create nested directories (best-effort, absolute paths only).
 */
static int ensure_dirs(char* path)
{
    if (!path || path[0] != '/')
        return -1;

    for (char* p = path + 1; *p; p++)
    {
        if (*p != '/')
            continue;

        *p = '\0';

        if (ensure_dir(path, 0755) != 0)
        {
            *p = '/';
            return -1;
        }

        *p = '/';
    }

    return ensure_dir(path, 0755);
}

/**
 * Resolve platform log root into out (without trailing day folder).
 */
static int resolve_base_dir(char* out, size_t out_size)
{
#if defined(__APPLE__)
    const char* home = getenv("HOME");
    if (home && *home)
    {
        int n = snprintf(out, out_size, "%s/Library/Logs/libchttpx", home);
        if (n > 0 && (size_t)n < out_size && ensure_dirs(out) == 0)
            return 0;
    }

    if (snprintf(out, out_size, "%s", CHTTPX_LOG_FALLBACK_BASE) >= (int)out_size)
        return -1;

    return ensure_dirs(out);
#else
    if (snprintf(out, out_size, "%s", CHTTPX_LOG_PRIMARY_BASE) < (int)out_size && ensure_dirs(out) == 0)
        return 0;
    if (snprintf(out, out_size, "%s", CHTTPX_LOG_FALLBACK_BASE) >= (int)out_size)
        return -1;

    return ensure_dirs(out);
#endif
}

/**
 * Refresh dated directory path when the calendar day changes.
 */
static int refresh_day_dir_locked(time_t now)
{
    struct tm local_tm;
    if (!localtime_r(&now, &local_tm))
        return -1;

    char stamp[16];
    if (strftime(stamp, sizeof(stamp), "%d%m%Y", &local_tm) == 0)
        return -1;

    if (g_ready && strcmp(g_day_stamp, stamp) == 0)
        return 0;

    char base[384];
    if (resolve_base_dir(base, sizeof(base)) != 0)
        return -1;

    int n = snprintf(g_day_dir, sizeof(g_day_dir), "%s/log_%s", base, stamp);
    if (n <= 0 || (size_t)n >= sizeof(g_day_dir))
        return -1;

    if (ensure_dirs(g_day_dir) != 0)
        return -1;

    close_files_locked();
    snprintf(g_day_stamp, sizeof(g_day_stamp), "%s", stamp);
    if (!g_ready)
    {
#if defined(__APPLE__)
        const char* platform = "macos";
#else
        const char* platform = "linux";
#endif
        /* Mark ready before recursive write from init message. */
        g_ready = 1;
        FILE* bootstrap = NULL;

        char path[576];
        snprintf(path, sizeof(path), "%s/info-dev.log", g_day_dir);

        bootstrap = fopen(path, "a");
        if (bootstrap)
        {
            char timebuf[32];
            strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &local_tm);

            fprintf(bootstrap, "%s [STDINFO] internal logger ready platform=%s dir=%s\n", timebuf, platform, g_day_dir);

            fclose(bootstrap);
        }
        return 0;
    }

    g_ready = 1;
    return 0;
}

/**
 * Map level to file name and label.
 */
static const char* level_file(int level)
{
    switch (level)
    {
    case LOG_ERROR:
        return "err-dev.log";
    case LOG_INFO:
        return "info-dev.log";
    default:
        return "debug-dev.log";
    }
}

static const char* level_name(int level)
{
    switch (level)
    {
    case LOG_ERROR:
        return "STDERROR";
    case LOG_INFO:
        return "STDINFO";
    default:
        return "STDDEBUG";
    }
}

/* Only the background writer keeps files open between messages. The
 * synchronous path also works before startup and after the last shutdown. */
static void write_record(int level, time_t now, const char* text, va_list* args)
{
    pthread_mutex_lock(&g_log_mutex);
    if (refresh_day_dir_locked(now) == 0)
    {
        FILE* fp = g_files[level];
        if (!fp)
        {
            char path[576];
            snprintf(path, sizeof(path), "%s/%s", g_day_dir, level_file(level));
            fp = fopen(path, "a");
            if (!args)
                g_files[level] = fp;
        }
        if (fp)
        {
            struct tm local_tm;
            char timebuf[32] = "unknown-time";
            if (localtime_r(&now, &local_tm))
                strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", &local_tm);
            fprintf(fp, "%s [%s] ", timebuf, level_name(level));
            if (args)
                vfprintf(fp, text, *args);
            else
                fputs(text, fp);
            fputc('\n', fp);
            if (g_files[level])
                fflush(fp);
            else
                fclose(fp);
        }
    }
    pthread_mutex_unlock(&g_log_mutex);
}

typedef struct
{
    time_t time;
    int level;
    char text[512];
} log_record_t;

enum { LOG_CAPACITY = 256 };
static log_record_t records[LOG_CAPACITY];
static size_t head, count, users;
static int running;
static pthread_t writer;
static pthread_mutex_t lifecycle = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;

static void* log_worker(void* unused)
{
    (void)unused;
    pthread_mutex_lock(&queue_lock);
    while (running || count)
    {
        if (!count)
        {
            pthread_cond_wait(&available, &queue_lock);
            continue;
        }
        log_record_t record = records[head];
        head = (head + 1) % LOG_CAPACITY;
        count--;
        pthread_mutex_unlock(&queue_lock);
        write_record(record.level, record.time, record.text, NULL);
        pthread_mutex_lock(&queue_lock);
    }
    pthread_mutex_unlock(&queue_lock);
    return NULL;
}

void _chttpx_log_start(void)
{
    pthread_mutex_lock(&lifecycle);
    if (++users == 1)
    {
        pthread_mutex_lock(&queue_lock);
        running = pthread_create(&writer, NULL, log_worker, NULL) == 0;
        pthread_mutex_unlock(&queue_lock);
    }
    pthread_mutex_unlock(&lifecycle);
}

void _chttpx_log_stop(void)
{
    pthread_mutex_lock(&lifecycle);
    if (--users == 0)
    {
        pthread_mutex_lock(&queue_lock);
        int join = running;
        running = 0;
        pthread_cond_signal(&available);
        pthread_mutex_unlock(&queue_lock);
        if (join)
            pthread_join(writer, NULL);
        pthread_mutex_lock(&g_log_mutex);
        close_files_locked();
        pthread_mutex_unlock(&g_log_mutex);
    }
    pthread_mutex_unlock(&lifecycle);
}

static void log_write(int level, const char* fmt, va_list args)
{
    if (!fmt || level > g_log_level)
        return;

    time_t now = time(NULL);
    va_list copy;
    va_copy(copy, args);
    if (level != LOG_ERROR)
    {
        pthread_mutex_lock(&queue_lock);
        if (running && count < LOG_CAPACITY)
        {
            log_record_t* record = &records[(head + count) % LOG_CAPACITY];
            int len = vsnprintf(record->text, sizeof(record->text), fmt, args);
            if (len >= 0 && (size_t)len < sizeof(record->text))
            {
                record->level = level;
                record->time = now;
                if (++count == 1)
                    pthread_cond_signal(&available);
                pthread_mutex_unlock(&queue_lock);
                va_end(copy);
                return;
            }
        }
        pthread_mutex_unlock(&queue_lock);
    }
    /* Preserve complete messages on overflow and report errors immediately. */
    write_record(level, now, fmt, &copy);
    va_end(copy);
}

void _chttpx_sys_log_error(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    log_write(LOG_ERROR, fmt, args);
    va_end(args);
}

void _chttpx_sys_log_info(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    log_write(LOG_INFO, fmt, args);
    va_end(args);
}

void _chttpx_sys_log_debug(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    log_write(LOG_DEBUG, fmt, args);
    va_end(args);
}
