#ifndef SCADUP_LOGGING_H
#define SCADUP_LOGGING_H

#ifndef LOG_TAG
#define LOG_TAG "scadup"
#endif

#ifdef _MSC_VER
// MSVC flags localtime()/gmtime() as unsafe (C4996); the _s variants add nothing here
#pragma warning(disable:4996)
#endif

#include <stdio.h>
#include <time.h>
#include <stdarg.h>
#include <string.h>
#include <mutex>
#ifdef _WIN32
inline const char* basename(const char* name)
{
    const char* base = name;
    for (const char* ptr = name; *ptr; ++ptr) {
        if (*ptr == '/' || *ptr == '\\') base = ptr + 1;
    }
    return base;
}
#else
#include <libgen.h>
#endif
#ifdef __ANDROID__
#include <android/log.h>
/** Log threshold: LOGD is dropped unless built with -DLOG_LEVEL=ANDROID_LOG_DEBUG.
    Kept in step with the main project's copy (cpp/utils/logging.h). */
#ifndef LOG_LEVEL
#define LOG_LEVEL ANDROID_LOG_INFO
#endif
#ifdef __cplusplus
#define _LOG_(level, fmt, ...) do { if ((level) >= LOG_LEVEL) { \
        __android_log_print(level, LOG_TAG,"(%s:%d)[%s]: " fmt, \
            basename(const_cast<char*>(__FILE__)), __LINE__, __FUNCTION__, ##__VA_ARGS__); \
    } } while (0)
#else
#define _LOG_(level, fmt, ...) do { if ((level) >= LOG_LEVEL) { \
        __android_log_print(level, LOG_TAG,"(%s:%d)[%s]: " fmt, \
            basename(__FILE__), __LINE__, __FUNCTION__, ##__VA_ARGS__); \
    } } while (0)
#endif
#define LOGD(fmt, ...) _LOG_(ANDROID_LOG_DEBUG, fmt, ##__VA_ARGS__)
#define LOGI(fmt, ...) _LOG_(ANDROID_LOG_INFO, fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) _LOG_(ANDROID_LOG_WARN, fmt, ##__VA_ARGS__)
#define LOGE(fmt, ...) _LOG_(ANDROID_LOG_ERROR, fmt, ##__VA_ARGS__)
#else
#ifdef NOTIME
#define TIME_ARGS(_ptm)
#define TIME_FORMAT
#else
#define TIME_ARGS(_ptm) ((_ptm)->tm_year + 1900), ((_ptm)->tm_mon + 1), (_ptm)->tm_mday, (_ptm)->tm_hour, (_ptm)->tm_min, (_ptm)->tm_sec
#define TIME_FORMAT "[%d-%d-%d/%02d:%02d:%02d]"
#endif //NOTIME
#ifdef NOLOCATE
#define LOCATE_ARGS
#define LOCATE_FORMAT
#else
#define LOCATE_ARGS(_module) _module,basename(const_cast<char*>(__FILE__)),__LINE__,__FUNCTION__
#define LOCATE_FORMAT "[%s](%s:%d)[%s]: "
#endif //NOLOCATE
inline struct tm* times()
{
    time_t now = time(NULL);
    static thread_local struct tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
    return &local;
#else
    return localtime_r(&now, &local);
#endif
}
#if defined(__GNUC__) || defined(__clang__)
#define SCADUP_PRINTF_ATTR(fmt, args) __attribute__((format(printf, fmt, args)))
#else
#define SCADUP_PRINTF_ATTR(fmt, args)
#endif
inline void logger(const char* fm, ...) SCADUP_PRINTF_ATTR(1, 2);
inline void logger(const char* fm, ...)
{
    // Serialize the whole line: broker/client threads share stdout
    static std::mutex logMutex;
    std::lock_guard<std::mutex> lock(logMutex);
    va_list args;
    va_start(args, fm);
    static_cast<void>(vprintf(fm, args));
    va_end(args);
    static_cast<void>(printf("\n"));
    static_cast<void>(fflush(stdout));
}
// The log macros concatenate TIME_FORMAT / LOCATE_FORMAT with a caller literal, which
// clang cannot prove -- -Wformat-nonliteral is off, -Wformat stays on
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#endif
#define LOGD(fmt, ...) logger(TIME_FORMAT "[DEBUG]" LOCATE_FORMAT fmt, TIME_ARGS(times()), LOCATE_ARGS(LOG_TAG),##__VA_ARGS__)
#define LOGI(fmt, ...) logger(TIME_FORMAT "[INFO]" LOCATE_FORMAT fmt, TIME_ARGS(times()), LOCATE_ARGS(LOG_TAG),##__VA_ARGS__)
#define LOGW(fmt, ...) logger(TIME_FORMAT "[WARN]" LOCATE_FORMAT fmt, TIME_ARGS(times()), LOCATE_ARGS(LOG_TAG),##__VA_ARGS__)
#define LOGE(fmt, ...) logger(TIME_FORMAT "[ERROR]" LOCATE_FORMAT fmt, TIME_ARGS(times()), LOCATE_ARGS(LOG_TAG),##__VA_ARGS__)
#endif //ANDROID
#endif //SCADUP_LOGGING_H
