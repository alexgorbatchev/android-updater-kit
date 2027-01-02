// C23 JNI bridge connecting Blood's `android_updater_kit` package to
// `io.github.alexgorbatchev.updater.NativeBridge` on Android, with clean
// no-op stubs on non-Android platforms so apps build and test on desktop.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct AndroidUpdaterSnapshotHeader {
    uint64_t revision;
    int32_t kind;
    int32_t reason;
    int64_t done;
    int64_t size;
    uint32_t version_len;
    uint32_t notes_len;
    uint32_t detail_len;
    uint32_t _pad;
} AndroidUpdaterSnapshotHeader;

_Static_assert(sizeof(AndroidUpdaterSnapshotHeader) == 48u, "SnapshotHeader must be 48 bytes");

enum {
    UPDATER_OK = 0u,
    UPDATER_ERR_ALREADY_STARTED = 1u,
    UPDATER_ERR_NOT_SUPPORTED = 2u,
    UPDATER_ERR_JAVA_FAILED = 3u,
    UPDATER_ERR_INVALID_ARGS = 4u,
};

#if defined(__ANDROID__)

#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>

#define UPDATER_LOG_TAG "AndroidUpdaterKit"
#define UPDATER_MAX_VERSION 256u
#define UPDATER_MAX_NOTES   16384u
#define UPDATER_MAX_DETAIL  512u

typedef int (*android_log_write_fn)(int prio, const char *tag, const char *text);

static void updater_log_error(const char *msg) {
    static android_log_write_fn fn = NULL;
    static bool tried = false;
    if (!tried) {
        tried = true;
        void *lib = dlopen("liblog.so", RTLD_LAZY);
        if (lib) {
            fn = (android_log_write_fn)dlsym(lib, "__android_log_write");
        }
    }
    if (fn) {
        fn(6 /* ANDROID_LOG_ERROR */, UPDATER_LOG_TAG, msg);
    }
}

static pthread_mutex_t g_start_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_state_mu = PTHREAD_MUTEX_INITIALIZER;

static _Atomic uint32_t g_started = 0u;
static _Atomic uint64_t g_revision = 0u;

static JavaVM *g_vm = NULL;
static jobject g_updater = NULL;
static jmethodID g_m_check = NULL;
static jmethodID g_m_check_every = NULL;
static jmethodID g_m_install = NULL;
static jmethodID g_m_cancel = NULL;

static int32_t g_kind = 0;
static int32_t g_reason = 0;
static int64_t g_done = 0;
static int64_t g_size = 0;
static uint8_t g_version[UPDATER_MAX_VERSION];
static uint32_t g_version_len = 0u;
static uint8_t g_notes[UPDATER_MAX_NOTES];
static uint32_t g_notes_len = 0u;
static uint8_t g_detail[UPDATER_MAX_DETAIL];
static uint32_t g_detail_len = 0u;

static bool jni_check_and_log(JNIEnv *env, const char *where) {
    if (!(*env)->ExceptionCheck(env)) return false;
    updater_log_error(where);
    (*env)->ExceptionDescribe(env);
    (*env)->ExceptionClear(env);
    return true;
}

static JNIEnv *jni_attach(JavaVM *vm, bool *attached) {
    *attached = false;
    if (!vm) return NULL;
    void *raw = NULL;
    jint rc = (*vm)->GetEnv(vm, &raw, JNI_VERSION_1_6);
    if (rc == JNI_OK) return (JNIEnv *)raw;
    if (rc != JNI_EDETACHED) return NULL;
    JNIEnv *env = NULL;
    if ((*vm)->AttachCurrentThread(vm, (void *)&env, NULL) != JNI_OK || !env) return NULL;
    *attached = true;
    return env;
}

// Convert JNI Modified UTF-8 (CESU-8 surrogate pairs + 0xC0 0x80 null) to strict UTF-8
// without overflowing `dst_cap` or splitting a multibyte code point.
static uint32_t copy_mutf8_as_utf8(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap) {
    size_t i = 0u;
    size_t out = 0u;
    while (i < src_len) {
        uint8_t b0 = src[i];
        if (b0 < 0x80u) {
            if (out + 1u > dst_cap) break;
            dst[out++] = b0;
            i += 1u;
            continue;
        }
        // Modified UTF-8 encodes NUL as 0xC0 0x80; skip embedded NUL.
        if (b0 == 0xC0u && i + 1u < src_len && src[i + 1u] == 0x80u) {
            i += 2u;
            continue;
        }
        // Check for CESU-8 surrogate pair: ED [A0..AF] [80..BF] ED [B0..BF] [80..BF]
        if (b0 == 0xEDu && i + 5u < src_len &&
            src[i + 1u] >= 0xA0u && src[i + 1u] <= 0xAFu &&
            src[i + 3u] == 0xEDu &&
            src[i + 4u] >= 0xB0u && src[i + 4u] <= 0xBFu) {
            uint32_t hi = 0xD800u | (((uint32_t)(src[i + 1u] & 0x0Fu)) << 6) | (uint32_t)(src[i + 2u] & 0x3Fu);
            uint32_t lo = 0xDC00u | (((uint32_t)(src[i + 4u] & 0x0Fu)) << 6) | (uint32_t)(src[i + 5u] & 0x3Fu);
            uint32_t cp = 0x10000u + (((hi - 0xD800u) << 10) | (lo - 0xDC00u));
            if (out + 4u > dst_cap) break;
            dst[out++] = (uint8_t)(0xF0u | ((cp >> 18) & 0x07u));
            dst[out++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            dst[out++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            dst[out++] = (uint8_t)(0x80u | (cp & 0x3Fu));
            i += 6u;
            continue;
        }
        // Standard 2-byte or 3-byte UTF-8 sequence.
        size_t seq = (b0 < 0xE0u) ? 2u : ((b0 < 0xF0u) ? 3u : 4u);
        if (i + seq > src_len || out + seq > dst_cap) break;
        memcpy(dst + out, src + i, seq);
        out += seq;
        i += seq;
    }
    return (uint32_t)out;
}

static uint32_t copy_jstring_utf8(JNIEnv *env, jstring s, uint8_t *dst, size_t dst_cap) {
    if (!s || !dst || dst_cap == 0u) return 0u;
    const char *chars = (*env)->GetStringUTFChars(env, s, NULL);
    if (!chars) {
        (void)jni_check_and_log(env, "GetStringUTFChars");
        return 0u;
    }
    jsize len = (*env)->GetStringUTFLength(env, s);
    uint32_t n = copy_mutf8_as_utf8((const uint8_t *)chars, len > 0 ? (size_t)len : 0u, dst, dst_cap);
    (*env)->ReleaseStringUTFChars(env, s, chars);
    return n;
}

static void JNICALL jni_native_changed(
    JNIEnv *env,
    jclass cls,
    jint kind,
    jint reason,
    jlong done,
    jlong size,
    jstring jver,
    jstring jnotes,
    jstring jdetail) {
    (void)cls;
    uint8_t ver_tmp[UPDATER_MAX_VERSION];
    uint8_t notes_tmp[UPDATER_MAX_NOTES];
    uint8_t detail_tmp[UPDATER_MAX_DETAIL];
    uint32_t ver_len = copy_jstring_utf8(env, jver, ver_tmp, sizeof(ver_tmp));
    uint32_t notes_len = copy_jstring_utf8(env, jnotes, notes_tmp, sizeof(notes_tmp));
    uint32_t detail_len = copy_jstring_utf8(env, jdetail, detail_tmp, sizeof(detail_tmp));

    pthread_mutex_lock(&g_state_mu);
    g_kind = (int32_t)kind;
    g_reason = (int32_t)reason;
    g_done = (int64_t)done;
    g_size = (int64_t)size;
    g_version_len = ver_len;
    if (ver_len > 0u) memcpy(g_version, ver_tmp, ver_len);
    g_notes_len = notes_len;
    if (notes_len > 0u) memcpy(g_notes, notes_tmp, notes_len);
    g_detail_len = detail_len;
    if (detail_len > 0u) memcpy(g_detail, detail_tmp, detail_len);
    atomic_fetch_add_explicit(&g_revision, 1uLL, memory_order_release);
    pthread_mutex_unlock(&g_state_mu);
}

uint32_t android_updater_start(uint64_t vm_ptr, uint64_t activity_ptr) {
    if (vm_ptr == 0uLL || activity_ptr == 0uLL) return UPDATER_ERR_INVALID_ARGS;

    pthread_mutex_lock(&g_start_mu);
    if (atomic_load_explicit(&g_started, memory_order_acquire) != 0u) {
        pthread_mutex_unlock(&g_start_mu);
        return UPDATER_ERR_ALREADY_STARTED;
    }

    JavaVM *vm = (JavaVM *)(uintptr_t)vm_ptr;
    jobject activity = (jobject)(uintptr_t)activity_ptr;
    bool attached = false;
    JNIEnv *env = jni_attach(vm, &attached);
    if (!env) {
        pthread_mutex_unlock(&g_start_mu);
        return UPDATER_ERR_JAVA_FAILED;
    }

    uint32_t rc = UPDATER_ERR_JAVA_FAILED;
    jclass act_cls = NULL;
    jobject loader = NULL;
    jclass loader_cls = NULL;
    jstring bridge_name = NULL;
    jclass bridge_cls = NULL;
    jobject updater_local = NULL;
    jclass updater_cls = NULL;
    jobject updater_global = NULL;

    act_cls = (*env)->GetObjectClass(env, activity);
    if (jni_check_and_log(env, "GetObjectClass(activity)") || !act_cls) goto done;

    jmethodID m_get_loader = (*env)->GetMethodID(env, act_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    if (jni_check_and_log(env, "getClassLoader") || !m_get_loader) goto done;

    loader = (*env)->CallObjectMethod(env, activity, m_get_loader);
    if (jni_check_and_log(env, "CallObjectMethod(getClassLoader)") || !loader) goto done;

    loader_cls = (*env)->GetObjectClass(env, loader);
    if (jni_check_and_log(env, "GetObjectClass(loader)") || !loader_cls) goto done;

    jmethodID m_load = (*env)->GetMethodID(env, loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (jni_check_and_log(env, "loadClass") || !m_load) goto done;

    bridge_name = (*env)->NewStringUTF(env, "io.github.alexgorbatchev.updater.NativeBridge");
    if (jni_check_and_log(env, "NewStringUTF(NativeBridge)") || !bridge_name) goto done;

    bridge_cls = (jclass)(*env)->CallObjectMethod(env, loader, m_load, bridge_name);
    if (jni_check_and_log(env, "loadClass(NativeBridge)") || !bridge_cls) goto done;

    JNINativeMethod method = {
        .name = "changed",
        .signature = "(IIJJLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V",
        .fnPtr = (void *)jni_native_changed,
    };
    jint registered = (*env)->RegisterNatives(env, bridge_cls, &method, 1);
    if (jni_check_and_log(env, "RegisterNatives(changed)") || registered != JNI_OK) {
        goto done;
    }

    jmethodID m_start = (*env)->GetStaticMethodID(
        env,
        bridge_cls,
        "start",
        "(Landroid/app/Activity;)Lio/github/alexgorbatchev/updater/Updater;");
    if (jni_check_and_log(env, "GetStaticMethodID(start)") || !m_start) goto done;

    // `NativeBridge.start` may call `changed` synchronously via `engine.restore()`;
    // `g_state_mu` is not held here so re-entry into `jni_native_changed` cannot deadlock.
    updater_local = (*env)->CallStaticObjectMethod(env, bridge_cls, m_start, activity);
    if (jni_check_and_log(env, "NativeBridge.start") || !updater_local) goto done;

    updater_cls = (*env)->GetObjectClass(env, updater_local);
    if (jni_check_and_log(env, "GetObjectClass(Updater)") || !updater_cls) goto done;

    jmethodID m_check = (*env)->GetMethodID(env, updater_cls, "check", "()V");
    if (jni_check_and_log(env, "GetMethodID(check)") || !m_check) goto done;
    jmethodID m_check_every = (*env)->GetMethodID(env, updater_cls, "checkEvery", "(J)V");
    if (jni_check_and_log(env, "GetMethodID(checkEvery)") || !m_check_every) goto done;
    jmethodID m_install = (*env)->GetMethodID(env, updater_cls, "install", "()V");
    if (jni_check_and_log(env, "GetMethodID(install)") || !m_install) goto done;
    jmethodID m_cancel = (*env)->GetMethodID(env, updater_cls, "cancel", "()V");
    if (jni_check_and_log(env, "GetMethodID(cancel)") || !m_cancel) goto done;

    updater_global = (*env)->NewGlobalRef(env, updater_local);
    if (jni_check_and_log(env, "NewGlobalRef(Updater)") || !updater_global) goto done;

    g_vm = vm;
    g_updater = updater_global;
    g_m_check = m_check;
    g_m_check_every = m_check_every;
    g_m_install = m_install;
    g_m_cancel = m_cancel;
    atomic_store_explicit(&g_started, 1u, memory_order_release);
    rc = UPDATER_OK;

done:
    if (updater_cls) (*env)->DeleteLocalRef(env, updater_cls);
    if (updater_local) (*env)->DeleteLocalRef(env, updater_local);
    if (bridge_cls) (*env)->DeleteLocalRef(env, bridge_cls);
    if (bridge_name) (*env)->DeleteLocalRef(env, bridge_name);
    if (loader_cls) (*env)->DeleteLocalRef(env, loader_cls);
    if (loader) (*env)->DeleteLocalRef(env, loader);
    if (act_cls) (*env)->DeleteLocalRef(env, act_cls);
    if (attached) (*vm)->DetachCurrentThread(vm);
    pthread_mutex_unlock(&g_start_mu);
    return rc;
}

uint32_t android_updater_is_started(void) {
    return atomic_load_explicit(&g_started, memory_order_acquire);
}

static void call_void(jmethodID method, const char *name) {
    if (atomic_load_explicit(&g_started, memory_order_acquire) == 0u || !method) return;
    bool attached = false;
    JNIEnv *env = jni_attach(g_vm, &attached);
    if (!env) return;
    (*env)->CallVoidMethod(env, g_updater, method);
    (void)jni_check_and_log(env, name);
    if (attached) (*g_vm)->DetachCurrentThread(g_vm);
}

void android_updater_check(void) {
    call_void(g_m_check, "Updater.check");
}

void android_updater_check_every(uint64_t interval_ms) {
    if (atomic_load_explicit(&g_started, memory_order_acquire) == 0u || !g_m_check_every) return;
    bool attached = false;
    JNIEnv *env = jni_attach(g_vm, &attached);
    if (!env) return;
    jlong ms = interval_ms > (uint64_t)INT64_MAX ? (jlong)INT64_MAX : (jlong)interval_ms;
    (*env)->CallVoidMethod(env, g_updater, g_m_check_every, ms);
    (void)jni_check_and_log(env, "Updater.checkEvery");
    if (attached) (*g_vm)->DetachCurrentThread(g_vm);
}

void android_updater_install(void) {
    call_void(g_m_install, "Updater.install");
}

void android_updater_cancel(void) {
    call_void(g_m_cancel, "Updater.cancel");
}

uint64_t android_updater_revision(void) {
    return atomic_load_explicit(&g_revision, memory_order_acquire);
}

uint64_t android_updater_snapshot(
    AndroidUpdaterSnapshotHeader *hdr,
    uint8_t *ver_out,
    size_t ver_cap,
    uint8_t *notes_out,
    size_t notes_cap,
    uint8_t *detail_out,
    size_t detail_cap) {
    pthread_mutex_lock(&g_state_mu);
    uint64_t rev = atomic_load_explicit(&g_revision, memory_order_relaxed);
    if (hdr) {
        hdr->revision = rev;
        hdr->kind = g_kind;
        hdr->reason = g_reason;
        hdr->done = g_done;
        hdr->size = g_size;
        uint32_t vl = g_version_len;
        if (vl > ver_cap) vl = (uint32_t)ver_cap;
        uint32_t nl = g_notes_len;
        if (nl > notes_cap) nl = (uint32_t)notes_cap;
        uint32_t dl = g_detail_len;
        if (dl > detail_cap) dl = (uint32_t)detail_cap;
        hdr->version_len = vl;
        hdr->notes_len = nl;
        hdr->detail_len = dl;
        hdr->_pad = 0u;
        if (ver_out && vl > 0u) memcpy(ver_out, g_version, vl);
        if (notes_out && nl > 0u) memcpy(notes_out, g_notes, nl);
        if (detail_out && dl > 0u) memcpy(detail_out, g_detail, dl);
    }
    pthread_mutex_unlock(&g_state_mu);
    return rev;
}

#else

uint32_t android_updater_start(uint64_t vm_ptr, uint64_t activity_ptr) {
    (void)vm_ptr;
    (void)activity_ptr;
    return UPDATER_ERR_NOT_SUPPORTED;
}

uint32_t android_updater_is_started(void) {
    return 0u;
}

void android_updater_check(void) {}

void android_updater_check_every(uint64_t interval_ms) {
    (void)interval_ms;
}

void android_updater_install(void) {}

void android_updater_cancel(void) {}

uint64_t android_updater_revision(void) {
    return 0uLL;
}

uint64_t android_updater_snapshot(
    AndroidUpdaterSnapshotHeader *hdr,
    uint8_t *ver_out,
    size_t ver_cap,
    uint8_t *notes_out,
    size_t notes_cap,
    uint8_t *detail_out,
    size_t detail_cap) {
    (void)ver_out;
    (void)ver_cap;
    (void)notes_out;
    (void)notes_cap;
    (void)detail_out;
    (void)detail_cap;
    if (hdr) {
        memset(hdr, 0, sizeof(*hdr));
    }
    return 0uLL;
}

#endif
