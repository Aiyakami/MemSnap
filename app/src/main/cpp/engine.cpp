// engine.cpp — full native engine for the module.
//
// Everything the target process can observe lives here: Java reflection is
// done through JNI from this library, all sensitive string literals are
// compile-time obfuscated, the collection pass runs on its own pthread after
// a randomized delay (past the typical startup self-check window), and each
// image is written exactly once to its final path (no temp files).
#include <jni.h>

#include "obfstr.h"

#include <android/log.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

// ---------------------------------------------------------------- constants

constexpr size_t kMaxDexSize = 256u * 1024u * 1024u;
constexpr size_t kMaxCapturedBytes = 256u * 1024u * 1024u;

// NativeDexFile/DexFile layouts are private ART implementation details.  A
// cookie may point at either object with one or more pointer indirections
// before the actual DexFile, so keep the graph walk bounded.
constexpr size_t kObjectScanBytes = 2048u;
constexpr size_t kMaxGraphNodes = 16u;
constexpr int kMaxGraphDepth = 2;
constexpr int kMaxLoaderHops = 64;

constexpr int kEngineDefault = 0;
constexpr int kEngineData = 1;
constexpr int kEnginePointer = 2;

constexpr unsigned kFlagScanMain = 1u;
constexpr unsigned kFlagKeepName = 2u;

// ---------------------------------------------------------------- globals

JavaVM* g_vm = nullptr;
jclass g_entryClass = nullptr;   // global ref, module entry class
jclass g_bridgeClass = nullptr;  // global ref, XposedBridge
jmethodID g_bridgeLog = nullptr;
jobject g_ctx = nullptr;         // global ref, target Context

std::string g_pkg;
int g_engine = kEnginePointer;
unsigned g_flags = kFlagScanMain | kFlagKeepName;
int g_compat = 0;
int g_delayMinMs = 45 * 1000;
int g_delayMaxMs = 150 * 1000;
std::string g_outDir;
std::mutex g_runLock;

std::mutex g_capMutex;
std::vector<std::vector<uint8_t>> g_captured;
size_t g_capturedBytes = 0;

std::atomic<bool> g_workerScheduled{false};

// Only one of the two entry paths (legacy Entry / ModernHook) may start the
// engine per process; the rest is a silent no-op.
std::atomic<bool> g_engineStarted{false};

// Per-process record of persisted image digests.
std::unordered_set<std::string> g_writtenSha;

thread_local JNIEnv* g_tenv = nullptr;

// ---------------------------------------------------------------- logging

// XposedBridge.log reaches the LSPosed module log; logcat is the fallback
// (apps cannot read each other's logcat, so this stays operator-only).
void vlog(const char* format, ...) {
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    char line[544];
    const char* prefix = g_compat != 0 ? OB_STR("[DexDumper] ") : OB_STR("[vz] ");
    snprintf(line, sizeof(line), "%s%s", prefix, message);
    __android_log_print(ANDROID_LOG_INFO, OB_STR("vc"), "%s", line);
    if (g_tenv == nullptr || g_bridgeClass == nullptr || g_bridgeLog == nullptr) return;
    JNIEnv* env = g_tenv;
    jstring text = env->NewStringUTF(line);
    if (env->ExceptionCheck()) { env->ExceptionClear(); return; }
    env->CallStaticVoidMethod(g_bridgeClass, g_bridgeLog, text);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(text);
}

// ---------------------------------------------------------------- jni basics

std::string toCpp(JNIEnv* env, jstring s) {
    if (env == nullptr || s == nullptr) return {};
    const char* chars = env->GetStringUTFChars(s, nullptr);
    std::string result = chars != nullptr ? chars : "";
    if (chars != nullptr) env->ReleaseStringUTFChars(s, chars);
    return result;
}

jstring toJString(JNIEnv* env, const char* s) {
    return env->NewStringUTF(s);
}

// Read an instance field by walking the class hierarchy (subclass fields may
// hide a parent field of the same name).
jobject readField(JNIEnv* env, jobject target, const char* name) {
    if (env == nullptr || target == nullptr) return nullptr;
    jclass classClass = env->FindClass(OB_STR("java/lang/Class"));
    jclass fieldClass = env->FindClass(OB_STR("java/lang/reflect/Field"));
    if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); return nullptr; }
    if (classClass == nullptr || fieldClass == nullptr) return nullptr;
    const jmethodID getDeclaredField = env->GetMethodID(
            classClass, OB_STR("getDeclaredField"),
            OB_STR("(Ljava/lang/String;)Ljava/lang/reflect/Field;"));
    const jmethodID getSuperclass = env->GetMethodID(
            classClass, OB_STR("getSuperclass"), OB_STR("()Ljava/lang/Class;"));
    const jmethodID setAccessible = env->GetMethodID(
            fieldClass, OB_STR("setAccessible"), OB_STR("(Z)V"));
    const jmethodID get = env->GetMethodID(
            fieldClass, OB_STR("get"), OB_STR("(Ljava/lang/Object;)Ljava/lang/Object;"));
    if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); return nullptr; }
    jclass current = env->GetObjectClass(target);
    while (current != nullptr) {
        jstring fieldName = toJString(env, name);
        jobject field = env->CallObjectMethod(current, getDeclaredField, fieldName);
        env->DeleteLocalRef(fieldName);
        if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); field = nullptr; }
        if (field != nullptr) {
            env->CallVoidMethod(field, setAccessible, JNI_TRUE);
            if (env->ExceptionCheck() != JNI_FALSE) env->ExceptionClear();
            jobject value = env->CallObjectMethod(field, get, target);
            if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); value = nullptr; }
            env->DeleteLocalRef(field);
            env->DeleteLocalRef(current);
            env->DeleteLocalRef(classClass);
            env->DeleteLocalRef(fieldClass);
            return value;
        }
        jclass parent = reinterpret_cast<jclass>(
                env->CallObjectMethod(current, getSuperclass));
        if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); parent = nullptr; }
        env->DeleteLocalRef(current);
        current = parent;
    }
    env->DeleteLocalRef(classClass);
    env->DeleteLocalRef(fieldClass);
    return nullptr;
}

jobject callObjectMethod(JNIEnv* env, jobject obj, const char* name, const char* sig) {
    if (env == nullptr || obj == nullptr) return nullptr;
    jclass cls = env->GetObjectClass(obj);
    const jmethodID method = env->GetMethodID(cls, name, sig);
    if (env->ExceptionCheck() != JNI_FALSE || method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return nullptr;
    }
    jobject result = env->CallObjectMethod(obj, method);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); return nullptr; }
    return result;
}

jobject callObjectMethod1(JNIEnv* env, jobject obj, const char* name, const char* sig,
                          jvalue arg) {
    if (env == nullptr || obj == nullptr) return nullptr;
    jclass cls = env->GetObjectClass(obj);
    const jmethodID method = env->GetMethodID(cls, name, sig);
    if (env->ExceptionCheck() != JNI_FALSE || method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return nullptr;
    }
    jobject result = env->CallObjectMethodA(obj, method, &arg);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); return nullptr; }
    return result;
}

jint callIntMethod(JNIEnv* env, jobject obj, const char* name, const char* sig) {
    if (env == nullptr || obj == nullptr) return 0;
    jclass cls = env->GetObjectClass(obj);
    const jmethodID method = env->GetMethodID(cls, name, sig);
    if (env->ExceptionCheck() != JNI_FALSE || method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return 0;
    }
    const jint result = env->CallIntMethod(obj, method);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck() != JNI_FALSE) env->ExceptionClear();
    return result;
}

jlong callLongMethod(JNIEnv* env, jobject obj, const char* name, const char* sig) {
    if (env == nullptr || obj == nullptr) return 0;
    jclass cls = env->GetObjectClass(obj);
    const jmethodID method = env->GetMethodID(cls, name, sig);
    if (env->ExceptionCheck() != JNI_FALSE || method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return 0;
    }
    const jlong result = env->CallLongMethod(obj, method);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck() != JNI_FALSE) env->ExceptionClear();
    return result;
}

jboolean callBoolMethod(JNIEnv* env, jobject obj, const char* name, const char* sig) {
    if (env == nullptr || obj == nullptr) return JNI_FALSE;
    jclass cls = env->GetObjectClass(obj);
    const jmethodID method = env->GetMethodID(cls, name, sig);
    if (env->ExceptionCheck() != JNI_FALSE || method == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return JNI_FALSE;
    }
    const jboolean result = env->CallBooleanMethod(obj, method);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck() != JNI_FALSE) env->ExceptionClear();
    return result;
}

std::string callStringMethod(JNIEnv* env, jobject obj, const char* name, const char* sig) {
    jobject value = callObjectMethod(env, obj, name, sig);
    if (value == nullptr) return {};
    std::string result = toCpp(env, reinterpret_cast<jstring>(value));
    env->DeleteLocalRef(value);
    return result;
}

std::string filePath(JNIEnv* env, jobject file) {
    return callStringMethod(env, file, OB_STR("getAbsolutePath"),
                            OB_STR("()Ljava/lang/String;"));
}

// ---------------------------------------------------------------- fs helpers

bool mkdirs(const std::string& path) {
    size_t pos = 0;
    while (pos < path.size()) {
        size_t next = path.find('/', pos);
        if (next == std::string::npos) next = path.size();
        if (next > pos) {
            std::string segment = path.substr(0, next);
            if (mkdir(segment.c_str(), 0755) != 0 && errno != EEXIST) return false;
        }
        pos = next + 1;
    }
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool pathExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0;
}

bool writeAll(int fd, const uint8_t* bytes, size_t length) {
    size_t written = 0;
    while (written < length) {
        const ssize_t result = write(fd, bytes + written, length - written);
        if (result > 0) written += static_cast<size_t>(result);
        else if (result < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

bool preadAll(int fd, void* buffer, size_t length, off_t offset) {
    uint8_t* out = static_cast<uint8_t*>(buffer);
    size_t done = 0;
    while (done < length) {
        const ssize_t result = pread(fd, out + done, length - done, offset + static_cast<off_t>(done));
        if (result > 0) done += static_cast<size_t>(result);
        else if (result < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

bool appendFile(const std::string& path, const std::string& line) {
    const int fd = open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const bool ok = writeAll(fd, reinterpret_cast<const uint8_t*>(line.data()), line.size());
    close(fd);
    return ok;
}

// ---------------------------------------------------------------- memory maps

struct Map { uintptr_t start; uintptr_t end; int protection; };
pthread_mutex_t g_mapsLock = PTHREAD_MUTEX_INITIALIZER;
std::vector<Map> g_maps;

void refreshMaps() {
    std::vector<Map> maps;
    FILE* file = fopen(OB_STR("/proc/self/maps"), "r");
    if (file != nullptr) {
        char line[512];
        while (fgets(line, sizeof(line), file) != nullptr) {
            uintptr_t start = 0, end = 0;
            char permissions[5] = {0};
            if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %4s", &start, &end, permissions) >= 3
                    && start < end) {
                int protection = 0;
                if (permissions[0] == 'r') protection |= PROT_READ;
                if (permissions[1] == 'w') protection |= PROT_WRITE;
                if (permissions[2] == 'x') protection |= PROT_EXEC;
                maps.push_back({start, end, protection});
            }
        }
        fclose(file);
    }
    pthread_mutex_lock(&g_mapsLock);
    g_maps.swap(maps);
    pthread_mutex_unlock(&g_mapsLock);
}

bool rangeReadableCached(uintptr_t address, size_t length) {
    if (length == 0) return true;
    if (address > UINTPTR_MAX - length) return false;
    pthread_mutex_lock(&g_mapsLock);
    uintptr_t cursor = address;
    const uintptr_t end = address + length;
    while (cursor < end) {
        const Map* found = nullptr;
        for (const Map& map : g_maps) {
            if (cursor >= map.start && cursor < map.end) { found = &map; break; }
        }
        if (found == nullptr || !(found->protection & PROT_READ)) {
            pthread_mutex_unlock(&g_mapsLock);
            return false;
        }
        cursor = found->end < end ? found->end : end;
    }
    pthread_mutex_unlock(&g_mapsLock);
    return true;
}

bool rangeReadable(uintptr_t address, size_t length) {
    if (rangeReadableCached(address, length)) return true;
    refreshMaps();
    return rangeReadableCached(address, length);
}

int protectionAt(uintptr_t address) {
    pthread_mutex_lock(&g_mapsLock);
    for (const Map& map : g_maps) {
        if (address >= map.start && address < map.end) {
            const int protection = map.protection;
            pthread_mutex_unlock(&g_mapsLock);
            return protection;
        }
    }
    pthread_mutex_unlock(&g_mapsLock);
    return -1;
}

bool rangeMapped(uintptr_t address, size_t length) {
    if (length == 0 || address > UINTPTR_MAX - length) return false;
    pthread_mutex_lock(&g_mapsLock);
    uintptr_t cursor = address;
    const uintptr_t end = address + length;
    while (cursor < end) {
        const Map* found = nullptr;
        for (const Map& map : g_maps) {
            if (cursor >= map.start && cursor < map.end) { found = &map; break; }
        }
        if (found == nullptr) {
            pthread_mutex_unlock(&g_mapsLock);
            return false;
        }
        cursor = found->end < end ? found->end : end;
    }
    pthread_mutex_unlock(&g_mapsLock);
    return true;
}

uintptr_t pageStart(uintptr_t address, size_t pageSize) {
    return address & ~(static_cast<uintptr_t>(pageSize) - 1u);
}

// mprotect requires page-aligned ranges.
bool makeReadable(uintptr_t address, size_t length) {
    if (rangeReadable(address, length)) return true;
    if (!rangeMapped(address, length)) return false;
    const long configuredPageSize = sysconf(_SC_PAGESIZE);
    const size_t pageSize = configuredPageSize > 0
            ? static_cast<size_t>(configuredPageSize) : 4096u;
    if (address > UINTPTR_MAX - length) return false;
    const uintptr_t first = pageStart(address, pageSize);
    const uintptr_t last = pageStart(address + length - 1u, pageSize);
    for (uintptr_t page = first;; page += pageSize) {
        int protection = protectionAt(page);
        if (protection >= 0 && mprotect(reinterpret_cast<void*>(page), pageSize,
                                       protection | PROT_READ) != 0 && errno != EACCES) {
            vlog(OB_STR("mp fail %d"), errno);
        }
        if (page == last || page > UINTPTR_MAX - pageSize) break;
    }
    refreshMaps();
    return rangeReadable(address, length);
}

bool readMemory(uintptr_t address, void* destination, size_t length) {
    if (!makeReadable(address, length)) return false;
    std::memcpy(destination, reinterpret_cast<const void*>(address), length);
    return true;
}

bool readU32(uintptr_t address, uint32_t* value) {
    return value != nullptr && readMemory(address, value, sizeof(*value));
}

bool copyObjectWords(uintptr_t object, uintptr_t* words, size_t count) {
    if (words == nullptr || count == 0 || count > kObjectScanBytes / sizeof(uintptr_t)) return false;
    const size_t bytes = count * sizeof(uintptr_t);
    if (!makeReadable(object, bytes)) return false;
    std::memcpy(words, reinterpret_cast<const void*>(object), bytes);
    return true;
}

// ---------------------------------------------------------------- dex magic

enum class DexFormat { NONE, DEX, CDEX };

DexFormat dexFormat(uintptr_t address, char version[4]) {
    uint8_t magic[8] = {0};
    if (!readMemory(address, magic, sizeof(magic))) return DexFormat::NONE;
    if (magic[0] == 'd' && magic[1] == 'e' && magic[2] == 'x' && magic[3] == '\n'
            && magic[4] == '0' && magic[5] == '3' && magic[6] >= '5' && magic[6] <= '9'
            && magic[7] == '\0') {
        if (version != nullptr) {
            version[0] = static_cast<char>(magic[4]);
            version[1] = static_cast<char>(magic[5]);
            version[2] = static_cast<char>(magic[6]);
            version[3] = '\0';
        }
        return DexFormat::DEX;
    }
    if (magic[0] == 'c' && magic[1] == 'd' && magic[2] == 'e' && magic[3] == 'x'
            && magic[4] == '0' && magic[5] == '0' && magic[6] == '1' && magic[7] == '\0') {
        if (version != nullptr) std::memcpy(version, "001", 4);
        return DexFormat::CDEX;
    }
    return DexFormat::NONE;
}

// Validate a raw image and return the trimmed length (header file_size wins
// when plausible). Returns 0 when the buffer is not an image at all.
size_t validateImageBytes(const uint8_t* data, size_t capacity) {
    if (data == nullptr || capacity < 0x70 || capacity > kMaxDexSize) return 0;
    const bool dex = data[0] == 'd' && data[1] == 'e' && data[2] == 'x' && data[3] == '\n'
            && data[4] == '0' && data[5] == '3' && data[6] >= '5' && data[6] <= '9';
    const bool cdex = data[0] == 'c' && data[1] == 'd' && data[2] == 'e' && data[3] == 'x'
            && data[4] == '0' && data[5] == '0' && data[6] == '1';
    if (!dex && !cdex) return 0;
    uint32_t declared = 0;
    std::memcpy(&declared, data + 0x20, sizeof(declared));
    if (declared >= 0x70 && declared <= capacity) return declared;
    return capacity;
}

bool copyMemory(uintptr_t address, size_t length, std::vector<uint8_t>* output) {
    if (output == nullptr || length == 0 || length > kMaxDexSize) return false;
    output->resize(length);
    if (!makeReadable(address, length)) return false;
    if (rangeReadable(address, length)) {
        std::memcpy(output->data(), reinterpret_cast<const void*>(address), length);
        return true;
    }
    const long configuredPageSize = sysconf(_SC_PAGESIZE);
    const size_t pageSize = configuredPageSize > 0
            ? static_cast<size_t>(configuredPageSize) : 4096u;
    for (size_t offset = 0; offset < length;) {
        const size_t chunk = std::min(pageSize - ((address + offset) % pageSize), length - offset);
        if (!readMemory(address + offset, output->data() + offset, chunk)) return false;
        offset += chunk;
    }
    return true;
}

bool containsAscii(const std::vector<uint8_t>& bytes, const char* marker) {
    if (marker == nullptr || *marker == '\0') return false;
    const size_t length = std::strlen(marker);
    if (length == 0 || bytes.size() < length) return false;
    const auto it = std::search(bytes.begin(), bytes.end(), marker, marker + length);
    return it != bytes.end();
}

// Markers for the per-hook DEX files the hooking framework injects into the
// same ART cookie as the target payload.
bool isFrameworkImage(const std::vector<uint8_t>& image) {
    return containsAscii(image, OB_STR("LSPHooker"))
            || containsAscii(image, OB_STR("xposed/dummy"))
            || containsAscii(image, OB_STR("libxposed"))
            || containsAscii(image, OB_STR("XposedInterface"))
            || containsAscii(image, OB_STR("XC_MethodHook"));
}

// ---------------------------------------------------------------- sha1

struct Sha1Ctx {
    uint32_t h[5];
    uint64_t total;
    uint8_t buf[64];
    size_t bufLen;
};

uint32_t rol32(uint32_t v, unsigned b) { return (v << b) | (v >> (32 - b)); }

void sha1Init(Sha1Ctx* c) {
    c->h[0] = 0x67452301u; c->h[1] = 0xEFCDAB89u; c->h[2] = 0x98BADCFEu;
    c->h[3] = 0x10325476u; c->h[4] = 0xC3D2E1F0u;
    c->total = 0; c->bufLen = 0;
}

void sha1Process(Sha1Ctx* c, const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24)
             | (static_cast<uint32_t>(block[i * 4 + 1]) << 16)
             | (static_cast<uint32_t>(block[i * 4 + 2]) << 8)
             | static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t k, t;
        if (i < 20)      { k = 0x5A827999u; t = rol32(a, 5) + ((b & cc) | (~b & d)) + e + w[i] + k; }
        else if (i < 40) { k = 0x6ED9EBA1u; t = rol32(a, 5) + (b ^ cc ^ d) + e + w[i] + k; }
        else if (i < 60) { k = 0x8F1BBCDCu; t = rol32(a, 5) + ((b & cc) | (b & d) | (cc & d)) + e + w[i] + k; }
        else             { k = 0xCA62C1D6u; t = rol32(a, 5) + (b ^ cc ^ d) + e + w[i] + k; }
        e = d; d = cc; cc = rol32(b, 30); b = a; a = t;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}

void sha1Update(Sha1Ctx* c, const uint8_t* data, size_t n) {
    c->total += n;
    while (n > 0) {
        const size_t take = std::min(n, sizeof(c->buf) - c->bufLen);
        std::memcpy(c->buf + c->bufLen, data, take);
        c->bufLen += take; data += take; n -= take;
        if (c->bufLen == sizeof(c->buf)) {
            sha1Process(c, c->buf);
            c->bufLen = 0;
        }
    }
}

void sha1Final(Sha1Ctx* c, uint8_t out[20]) {
    const uint64_t bits = c->total * 8;
    uint8_t pad = 0x80;
    sha1Update(c, &pad, 1);
    const uint8_t zero = 0;
    while (c->bufLen != 56) sha1Update(c, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++) len[i] = static_cast<uint8_t>(bits >> (56 - i * 8));
    sha1Update(c, len, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4]     = static_cast<uint8_t>(c->h[i] >> 24);
        out[i * 4 + 1] = static_cast<uint8_t>(c->h[i] >> 16);
        out[i * 4 + 2] = static_cast<uint8_t>(c->h[i] >> 8);
        out[i * 4 + 3] = static_cast<uint8_t>(c->h[i]);
    }
}

// In-memory DEX images are routinely modified after load, so their header
// checksum/signature no longer match the content. Recompute both so tools
// accept the artifact directly.
void repairDexHeader(std::vector<uint8_t>* image) {
    if (image == nullptr || image->size() < 0x70) return;
    uint8_t* d = image->data();
    const bool dex = d[0] == 'd' && d[1] == 'e' && d[2] == 'x' && d[3] == '\n';
    const bool cdex = d[0] == 'c' && d[1] == 'd' && d[2] == 'e' && d[3] == 'x';
    if (!dex && !cdex) return;
    Sha1Ctx ctx;
    sha1Init(&ctx);
    sha1Update(&ctx, d + 0x20, image->size() - 0x20);
    uint8_t digest[20];
    sha1Final(&ctx, digest);
    std::memcpy(d + 0x0C, digest, sizeof(digest));
    const uint32_t adler = static_cast<uint32_t>(
            adler32(1L, d + 0x0C, static_cast<uInt>(image->size() - 0x0C)));
    std::memcpy(d + 0x08, &adler, sizeof(adler));
}

std::string sha1Hex(const uint8_t* data, size_t n) {
    Sha1Ctx c;
    sha1Init(&c);
    sha1Update(&c, data, n);
    uint8_t digest[20];
    sha1Final(&c, digest);
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(40);
    for (uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4]);
        out.push_back(kHex[byte & 0xf]);
    }
    return out;
}

// ---------------------------------------------------------------- zip reader

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool inflateAll(const std::vector<uint8_t>& in, std::vector<uint8_t>* out) {
    z_stream zs {};
    if (inflateInit2(&zs, -15) != Z_OK) return false;
    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = static_cast<uInt>(in.size());
    out->clear();
    std::vector<uint8_t> chunk(1u << 16);
    int ret = Z_OK;
    bool ok = false;
    do {
        zs.next_out = chunk.data();
        zs.avail_out = static_cast<uInt>(chunk.size());
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) break;
        out->insert(out->end(), chunk.data(), chunk.data() + (chunk.size() - zs.avail_out));
        if (ret == Z_STREAM_END) { ok = true; break; }
        if (ret == Z_BUF_ERROR && zs.avail_out > 0) break;  // no progress possible
        if (out->size() > kMaxDexSize) break;
    } while (zs.avail_in > 0 || zs.avail_out == 0);
    inflateEnd(&zs);
    return ok;
}

bool findEocd(const uint8_t* tail, size_t tailLen, uint32_t* cdOffset,
              uint32_t* cdSize, uint16_t* entries) {
    if (tailLen < 22) return false;
    size_t lowest = tailLen >= 22 + 65535 ? tailLen - 22 - 65535 : 0;
    for (size_t i = tailLen - 22; ; i--) {
        if (tail[i] == 'P' && tail[i + 1] == 'K' && tail[i + 2] == 5 && tail[i + 3] == 6) {
            const uint16_t commentLen = le16(tail + i + 20);
            if (i + 22 + commentLen == tailLen) {
                *entries = le16(tail + i + 10);
                *cdSize = le32(tail + i + 12);
                *cdOffset = le32(tail + i + 16);
                return true;
            }
        }
        if (i == lowest) return false;
    }
}

// Extract the primary class images ("classes*.dex") from an APK file.
void extractClassImages(const char* apkPath, std::vector<std::vector<uint8_t>>* out) {
    const int fd = open(apkPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size < 64) { close(fd); return; }
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    const size_t tailLen = static_cast<size_t>(std::min<uint64_t>(size, 66000));
    std::vector<uint8_t> tail(tailLen);
    if (!preadAll(fd, tail.data(), tailLen, static_cast<off_t>(size - tailLen))) {
        close(fd);
        return;
    }
    uint32_t cdOffset = 0, cdSize = 0;
    uint16_t entries = 0;
    if (!findEocd(tail.data(), tailLen, &cdOffset, &cdSize, &entries) || cdSize > (64u << 20)) {
        close(fd);
        return;
    }
    std::vector<uint8_t> cd(cdSize);
    if (!preadAll(fd, cd.data(), cdSize, static_cast<off_t>(cdOffset))) {
        close(fd);
        return;
    }
    size_t pos = 0;
    while (pos + 46 <= cd.size()) {
        if (le32(&cd[pos]) != 0x02014b50u) break;
        const uint16_t method = le16(&cd[pos + 10]);
        const uint32_t compSize = le32(&cd[pos + 20]);
        const uint16_t nameLen = le16(&cd[pos + 28]);
        const uint16_t extraLen = le16(&cd[pos + 30]);
        const uint16_t commentLen = le16(&cd[pos + 32]);
        const uint32_t localOffset = le32(&cd[pos + 42]);
        if (pos + 46 + nameLen > cd.size()) break;
        const std::string name(reinterpret_cast<const char*>(&cd[pos + 46]), nameLen);
        pos += 46u + nameLen + extraLen + commentLen;
        const bool isClassEntry = name.size() >= 10
                && name.compare(0, 7, OB_STR("classes")) == 0
                && name.compare(name.size() - 4, 4, OB_STR(".dex")) == 0;
        if (!isClassEntry) continue;
        uint8_t lh[30];
        if (!preadAll(fd, lh, sizeof(lh), static_cast<off_t>(localOffset))) continue;
        if (le32(lh) != 0x04034b50u) continue;
        const uint16_t localNameLen = le16(&lh[26]);
        const uint16_t localExtraLen = le16(&lh[28]);
        const off_t dataOffset = static_cast<off_t>(
                static_cast<uint64_t>(localOffset) + 30u + localNameLen + localExtraLen);
        std::vector<uint8_t> comp(compSize);
        if (compSize > 0 && !preadAll(fd, comp.data(), compSize, dataOffset)) continue;
        std::vector<uint8_t> plain;
        if (method == 0) {
            plain = std::move(comp);
        } else if (method == 8) {
            if (!inflateAll(comp, &plain)) continue;
        } else {
            continue;
        }
        const size_t trimmed = validateImageBytes(plain.data(), plain.size());
        if (trimmed == 0) continue;
        if (trimmed < plain.size()) plain.resize(trimmed);
        out->push_back(std::move(plain));
    }
    close(fd);
}

// ---------------------------------------------------------------- images

struct Image {
    std::vector<uint8_t> bytes;
    std::string origin;  // recorded only when keep_name is set
};

// ---------------------------------------------------------------- data capture

// Snapshot one ByteBuffer (direct or heap-backed) if it carries an image.
bool snapshotBuffer(JNIEnv* env, jobject buffer) {
    jclass bufferClass = env->FindClass(OB_STR("java/nio/ByteBuffer"));
    if (env->ExceptionCheck() != JNI_FALSE || bufferClass == nullptr) {
        env->ExceptionClear();
        return false;
    }
    const jint capacity = callIntMethod(env, buffer, OB_STR("capacity"), OB_STR("()I"));
    if (capacity < 0x70 || static_cast<size_t>(capacity) > kMaxDexSize) {
        env->DeleteLocalRef(bufferClass);
        return false;
    }

    std::vector<uint8_t> snapshot;
    if (callBoolMethod(env, buffer, OB_STR("isDirect"), OB_STR("()Z")) == JNI_TRUE) {
        const void* address = env->GetDirectBufferAddress(buffer);
        if (address == nullptr) {
            env->DeleteLocalRef(bufferClass);
            return false;
        }
        const size_t trimmed = validateImageBytes(
                static_cast<const uint8_t*>(address), static_cast<size_t>(capacity));
        if (trimmed == 0) {
            env->DeleteLocalRef(bufferClass);
            return false;
        }
        snapshot.assign(static_cast<const uint8_t*>(address),
                        static_cast<const uint8_t*>(address) + trimmed);
    } else if (callBoolMethod(env, buffer, OB_STR("hasArray"), OB_STR("()Z")) == JNI_TRUE) {
        jobject arrayObj = callObjectMethod(env, buffer, OB_STR("array"), OB_STR("()[B"));
        if (arrayObj == nullptr) {
            env->DeleteLocalRef(bufferClass);
            return false;
        }
        const jbyteArray array = reinterpret_cast<jbyteArray>(arrayObj);
        const jint offset = callIntMethod(env, buffer, OB_STR("arrayOffset"), OB_STR("()I"));
        jbyte* elements = env->GetByteArrayElements(array, nullptr);
        if (elements == nullptr) {
            env->DeleteLocalRef(arrayObj);
            env->DeleteLocalRef(bufferClass);
            return false;
        }
        const size_t trimmed = validateImageBytes(
                reinterpret_cast<const uint8_t*>(elements + offset),
                static_cast<size_t>(capacity));
        if (trimmed > 0) {
            snapshot.assign(reinterpret_cast<const uint8_t*>(elements + offset),
                            reinterpret_cast<const uint8_t*>(elements + offset) + trimmed);
        }
        env->ReleaseByteArrayElements(array, elements, JNI_ABORT);
        env->DeleteLocalRef(arrayObj);
        env->DeleteLocalRef(bufferClass);
        if (trimmed == 0) return false;
    } else {
        env->DeleteLocalRef(bufferClass);
        return false;
    }

    std::lock_guard<std::mutex> lock(g_capMutex);
    if (g_capturedBytes + snapshot.size() > kMaxCapturedBytes) return false;
    g_capturedBytes += snapshot.size();
    g_captured.push_back(std::move(snapshot));
    return true;
}

// Called from the DexPathList constructor hook (before and after: ART may
// consume or reuse the buffers between the two).
void captureFromParam(JNIEnv* env, jobject param) {
    jobject args = readField(env, param, OB_STR("args"));
    if (args == nullptr) return;
    jclass objectArrayClass = env->FindClass(OB_STR("[Ljava/lang/Object;"));
    if (env->ExceptionCheck() != JNI_FALSE || objectArrayClass == nullptr) {
        env->ExceptionClear();
        return;
    }
    if (!env->IsInstanceOf(args, objectArrayClass)) {
        env->DeleteLocalRef(objectArrayClass);
        env->DeleteLocalRef(args);
        return;
    }
    const jobjectArray array = reinterpret_cast<jobjectArray>(args);
    const jsize count = env->GetArrayLength(array);
    jclass bufferArrayClass = env->FindClass(OB_STR("[Ljava/nio/ByteBuffer;"));
    if (env->ExceptionCheck() != JNI_FALSE || bufferArrayClass == nullptr) {
        env->ExceptionClear();
        bufferArrayClass = nullptr;
    }
    for (jsize i = 0; i < count; i++) {
        jobject element = env->GetObjectArrayElement(array, i);
        if (element == nullptr) continue;
        if (bufferArrayClass != nullptr && env->IsInstanceOf(element, bufferArrayClass)) {
            const jobjectArray buffers = reinterpret_cast<jobjectArray>(element);
            const jsize inner = env->GetArrayLength(buffers);
            for (jsize j = 0; j < inner; j++) {
                jobject buffer = env->GetObjectArrayElement(buffers, j);
                if (buffer != nullptr) snapshotBuffer(env, buffer);
                env->DeleteLocalRef(buffer);
            }
        }
        env->DeleteLocalRef(element);
    }
    if (bufferArrayClass != nullptr) env->DeleteLocalRef(bufferArrayClass);
    env->DeleteLocalRef(objectArrayClass);
    env->DeleteLocalRef(args);
}

// ---------------------------------------------------------------- pointer mode

uintptr_t normalizePointer(uintptr_t value) {
#if defined(__aarch64__)
    return value & UINT64_C(0x00ffffffffffffff);
#else
    return value;
#endif
}

struct Collector {
    std::vector<Image>* out = nullptr;
    std::unordered_set<uintptr_t> seenBegins;
    std::unordered_set<uintptr_t> skippedBegins;
    size_t count = 0;

    bool collect(uintptr_t begin, size_t hintedSize) {
        if (begin == 0 || out == nullptr) return false;
        if (skippedBegins.count(begin) != 0) return false;
        if (!seenBegins.insert(begin).second) return false;
        char version[4] = {0};
        const DexFormat format = dexFormat(begin, version);
        if (format == DexFormat::NONE) { seenBegins.erase(begin); return false; }
        uint32_t declaredSize = 0;
        size_t imageSize = 0;
        if (readU32(begin + 0x20, &declaredSize) && declaredSize >= 0x70
                && declaredSize <= kMaxDexSize) imageSize = declaredSize;
        if ((imageSize < 0x70 || imageSize > kMaxDexSize)
                && hintedSize >= 0x70 && hintedSize <= kMaxDexSize) imageSize = hintedSize;
        if (imageSize < 0x70 || imageSize > kMaxDexSize) { seenBegins.erase(begin); return false; }
        Image image;
        if (!copyMemory(begin, imageSize, &image.bytes)) { seenBegins.erase(begin); return false; }
        if (isFrameworkImage(image.bytes)) {
            skippedBegins.insert(begin);
            seenBegins.erase(begin);
            return false;
        }
        out->push_back(std::move(image));
        ++count;
        return true;
    }
};

size_t tryDumpDirect(uintptr_t candidate, Collector* collector) {
    candidate = normalizePointer(candidate);
    if (candidate == 0 || !rangeReadableCached(candidate, sizeof(uintptr_t))) return 0;
    char version[4] = {0};
    if (dexFormat(candidate, version) == DexFormat::NONE) return 0;
    return collector->collect(candidate, 0) ? 1u : 0u;
}

size_t tryDumpBeginInStruct(uintptr_t object, Collector* collector) {
    if (object == 0) return 0;
    constexpr size_t kWordCount = kObjectScanBytes / sizeof(uintptr_t);
    uintptr_t words[kWordCount] = {};
    if (!copyObjectWords(object, words, kWordCount)) return 0;
    size_t dumped = 0;
    for (size_t index = 0; index + 1 < kWordCount; index++) {
        const uintptr_t begin = normalizePointer(words[index]);
        if (begin == 0 || !rangeReadableCached(begin, sizeof(uintptr_t))) continue;
        char version[4] = {0};
        if (dexFormat(begin, version) == DexFormat::NONE) continue;
        if (collector->collect(begin, static_cast<size_t>(words[index + 1]))) ++dumped;
    }
    return dumped;
}

size_t scanCookieGraph(uintptr_t root, Collector* collector) {
    root = normalizePointer(root);
    if (root == 0) return 0;
    struct Node { uintptr_t address; int depth; };
    std::deque<Node> pending;
    std::unordered_set<uintptr_t> visited;
    pending.push_back({root, 0});
    size_t dumped = 0;
    while (!pending.empty() && visited.size() < kMaxGraphNodes) {
        const Node node = pending.front();
        pending.pop_front();
        const uintptr_t object = normalizePointer(node.address);
        if (object == 0 || !visited.insert(object).second) continue;
        constexpr size_t kWordCount = kObjectScanBytes / sizeof(uintptr_t);
        uintptr_t words[kWordCount] = {};
        if (!copyObjectWords(object, words, kWordCount)) continue;
        for (size_t index = 0; index < kWordCount; index++) {
            const uintptr_t pointer = normalizePointer(words[index]);
            if (pointer == 0 || pointer == object
                    || !rangeReadableCached(pointer, sizeof(uintptr_t))) continue;
            char version[4] = {0};
            if (dexFormat(pointer, version) != DexFormat::NONE) {
                if (collector->collect(pointer, 0)) ++dumped;
                continue;  // image bytes are not ART objects; do not enqueue
            }
            if (node.depth >= kMaxGraphDepth || visited.size() >= kMaxGraphNodes) continue;
            pending.push_back({pointer, node.depth + 1});
        }
    }
    vlog(OB_STR("graph nodes=%zu hit=%zu"), visited.size(), dumped);
    return dumped;
}

size_t dumpFromPointer(uintptr_t dexFilePointer, Collector* collector) {
    dexFilePointer = normalizePointer(dexFilePointer);
    if (dexFilePointer == 0) return 0;
    size_t dumped = tryDumpDirect(dexFilePointer, collector);
    dumped += tryDumpBeginInStruct(dexFilePointer, collector);
    dumped += scanCookieGraph(dexFilePointer, collector);
    return dumped;
}

// Resolve a dalvik.system.DexFile object's cookie and scan every native
// image it references.
size_t dumpDexFileObject(JNIEnv* env, jobject dexFile, Collector* collector,
                         std::string* originOut) {
    refreshMaps();
    jobject cookie = readField(env, dexFile, OB_STR("mCookie"));
    if (cookie == nullptr) cookie = readField(env, dexFile, OB_STR("mInternalCookie"));
    if (originOut != nullptr) {
        jobject fileName = readField(env, dexFile, OB_STR("mFileName"));
        if (fileName != nullptr) {
            *originOut = toCpp(env, reinterpret_cast<jstring>(fileName));
            env->DeleteLocalRef(fileName);
        }
    }
    if (cookie == nullptr) return 0;

    std::vector<uintptr_t> candidates;
    jclass longArrayClass = env->FindClass(OB_STR("[J"));
    jclass longClass = env->FindClass(OB_STR("java/lang/Long"));
    jclass integerClass = env->FindClass(OB_STR("java/lang/Integer"));
    jclass stringClass = env->FindClass(OB_STR("java/lang/String"));
    if (env->ExceptionCheck() != JNI_FALSE) env->ExceptionClear();
    if (longArrayClass != nullptr && env->IsInstanceOf(cookie, longArrayClass)) {
        const jlongArray array = reinterpret_cast<jlongArray>(cookie);
        const jsize count = env->GetArrayLength(array);
        std::vector<jlong> values(static_cast<size_t>(count));
        env->GetLongArrayRegion(array, 0, count, values.data());
        for (jlong value : values) candidates.push_back(static_cast<uintptr_t>(value));
    } else if (longClass != nullptr && env->IsInstanceOf(cookie, longClass)) {
        candidates.push_back(static_cast<uintptr_t>(
                callLongMethod(env, cookie, OB_STR("longValue"), OB_STR("()J"))));
    } else if (integerClass != nullptr && env->IsInstanceOf(cookie, integerClass)) {
        candidates.push_back(static_cast<uintptr_t>(static_cast<uint32_t>(
                callIntMethod(env, cookie, OB_STR("intValue"), OB_STR("()I")))));
    } else if (stringClass != nullptr && env->IsInstanceOf(cookie, stringClass)) {
        vlog(OB_STR("cookie is a path; skip"));
    } else {
        vlog(OB_STR("unknown cookie type"));
    }
    if (longArrayClass != nullptr) env->DeleteLocalRef(longArrayClass);
    if (longClass != nullptr) env->DeleteLocalRef(longClass);
    if (integerClass != nullptr) env->DeleteLocalRef(integerClass);
    if (stringClass != nullptr) env->DeleteLocalRef(stringClass);
    env->DeleteLocalRef(cookie);

    size_t dumped = 0;
    for (uintptr_t candidate : candidates) {
        if (candidate == 0) continue;
        dumped += dumpFromPointer(candidate, collector);
    }
    return dumped;
}

// ---------------------------------------------------------------- loader walk

struct LoaderEntry {
    jobject dexFile;      // local ref, may be null
    std::string path;     // element path (may be empty)
};

// Walk the ClassLoader parent chain and collect DexPathList elements.
void walkLoaders(JNIEnv* env, jobject root, std::vector<LoaderEntry>* out) {
    jobject loader = root;
    for (int hop = 0; loader != nullptr && hop < kMaxLoaderHops; hop++) {
        jobject pathList = readField(env, loader, OB_STR("pathList"));
        if (pathList != nullptr) {
            jobject elements = readField(env, pathList, OB_STR("dexElements"));
            if (elements != nullptr) {
                jclass objectArrayClass = env->FindClass(OB_STR("[Ljava/lang/Object;"));
                if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); objectArrayClass = nullptr; }
                if (objectArrayClass != nullptr && env->IsInstanceOf(elements, objectArrayClass)) {
                    const jobjectArray array = reinterpret_cast<jobjectArray>(elements);
                    const jsize count = env->GetArrayLength(array);
                    jclass fileClass = env->FindClass(OB_STR("java/io/File"));
                    if (env->ExceptionCheck() != JNI_FALSE) { env->ExceptionClear(); fileClass = nullptr; }
                    for (jsize i = 0; i < count; i++) {
                        jobject element = env->GetObjectArrayElement(array, i);
                        if (element == nullptr) continue;
                        LoaderEntry entry;
                        entry.dexFile = readField(env, element, OB_STR("dexFile"));
                        jobject pathObject = readField(env, element, OB_STR("path"));
                        if (pathObject != nullptr) {
                            if (fileClass != nullptr && env->IsInstanceOf(pathObject, fileClass)) {
                                entry.path = filePath(env, pathObject);
                            } else {
                                entry.path = callStringMethod(env, pathObject,
                                        OB_STR("toString"), OB_STR("()Ljava/lang/String;"));
                            }
                            env->DeleteLocalRef(pathObject);
                        }
                        if (entry.dexFile != nullptr || !entry.path.empty()) {
                            out->push_back(std::move(entry));
                        }
                        env->DeleteLocalRef(element);
                    }
                    if (fileClass != nullptr) env->DeleteLocalRef(fileClass);
                    env->DeleteLocalRef(objectArrayClass);
                }
                env->DeleteLocalRef(elements);
            }
            env->DeleteLocalRef(pathList);
        }
        jobject parent = callObjectMethod(env, loader, OB_STR("getParent"),
                                          OB_STR("()Ljava/lang/ClassLoader;"));
        env->DeleteLocalRef(loader);
        loader = parent;
    }
}

// ---------------------------------------------------------------- collection

bool readFileImage(const std::string& path, Image* out) {
    if (path.empty()) return false;
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return false;
    if (st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > kMaxDexSize) return false;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    out->bytes.resize(static_cast<size_t>(st.st_size));
    const bool ok = preadAll(fd, out->bytes.data(), out->bytes.size(), 0);
    close(fd);
    if (!ok) return false;
    const size_t trimmed = validateImageBytes(out->bytes.data(), out->bytes.size());
    if (trimmed > 0 && trimmed < out->bytes.size()) out->bytes.resize(trimmed);
    out->origin = path;
    return true;
}

void collectImages(JNIEnv* env, std::vector<Image>* images) {
    const bool keepName = (g_flags & kFlagKeepName) != 0;

    if (g_engine == kEngineDefault) {
        if ((g_flags & kFlagScanMain) != 0) {
            jobject appInfo = callObjectMethod(env, g_ctx, OB_STR("getApplicationInfo"),
                                               OB_STR("()Landroid/content/pm/ApplicationInfo;"));
            if (appInfo != nullptr) {
                jobject source = readField(env, appInfo, OB_STR("sourceDir"));
                if (source != nullptr) {
                    std::string apk = toCpp(env, reinterpret_cast<jstring>(source));
                    env->DeleteLocalRef(source);
                    std::vector<std::vector<uint8_t>> extracted;
                    extractClassImages(apk.c_str(), &extracted);
                    for (auto& bytes : extracted) {
                        Image image;
                        image.bytes = std::move(bytes);
                        images->push_back(std::move(image));
                    }
                }
                jobject splits = readField(env, appInfo, OB_STR("splitPublicSourceDirs"));
                if (splits != nullptr) {
                    jclass stringArrayClass = env->FindClass(OB_STR("[Ljava/lang/String;"));
                    if (env->ExceptionCheck() != JNI_FALSE) {
                        env->ExceptionClear();
                        stringArrayClass = nullptr;
                    }
                    if (stringArrayClass != nullptr && env->IsInstanceOf(splits, stringArrayClass)) {
                        const jobjectArray array = reinterpret_cast<jobjectArray>(splits);
                        const jsize count = env->GetArrayLength(array);
                        for (jsize i = 0; i < count; i++) {
                            jstring split = reinterpret_cast<jstring>(
                                    env->GetObjectArrayElement(array, i));
                            if (split == nullptr) continue;
                            std::string apk = toCpp(env, split);
                            std::vector<std::vector<uint8_t>> extracted;
                            extractClassImages(apk.c_str(), &extracted);
                            for (auto& bytes : extracted) {
                                Image image;
                                image.bytes = std::move(bytes);
                                images->push_back(std::move(image));
                            }
                            env->DeleteLocalRef(split);
                        }
                        env->DeleteLocalRef(stringArrayClass);
                    }
                    env->DeleteLocalRef(splits);
                }
                env->DeleteLocalRef(appInfo);
            }
        }
        jobject loader = callObjectMethod(env, g_ctx, OB_STR("getClassLoader"),
                                          OB_STR("()Ljava/lang/ClassLoader;"));
        std::vector<LoaderEntry> entries;
        walkLoaders(env, loader, &entries);
        for (LoaderEntry& entry : entries) {
            if (entry.path.size() >= 5) {
                const std::string tail = entry.path.substr(entry.path.size() - 4);
                if (tail.compare(OB_STR(".apk")) == 0) {
                    std::vector<std::vector<uint8_t>> extracted;
                    extractClassImages(entry.path.c_str(), &extracted);
                    for (auto& bytes : extracted) {
                        Image image;
                        image.bytes = std::move(bytes);
                        images->push_back(std::move(image));
                    }
                } else if (tail.compare(OB_STR(".dex")) == 0
                        || tail.compare(OB_STR("odex")) == 0
                        || tail.compare(OB_STR("vdex")) == 0
                        || tail.compare(OB_STR("cdex")) == 0
                        || tail.compare(OB_STR(".art")) == 0) {
                    Image image;
                    if (readFileImage(entry.path, &image)) {
                        if (!keepName) image.origin.clear();
                        images->push_back(std::move(image));
                    }
                }
            }
            if (entry.dexFile != nullptr) env->DeleteLocalRef(entry.dexFile);
        }
        return;
    }

    if (g_engine == kEngineData) {
        std::vector<std::vector<uint8_t>> captured;
        {
            std::lock_guard<std::mutex> lock(g_capMutex);
            captured.swap(g_captured);
            g_capturedBytes = 0;
        }
        for (auto& bytes : captured) {
            Image image;
            image.bytes = std::move(bytes);
            images->push_back(std::move(image));
        }
        return;
    }

    // pointer mode
    refreshMaps();
    jobject loader = callObjectMethod(env, g_ctx, OB_STR("getClassLoader"),
                                      OB_STR("()Ljava/lang/ClassLoader;"));
    std::vector<LoaderEntry> entries;
    walkLoaders(env, loader, &entries);
    Collector collector;
    collector.out = images;
    for (LoaderEntry& entry : entries) {
        if (entry.dexFile == nullptr) continue;
        std::string origin;
        const size_t before = images->size();
        const size_t dumped = dumpDexFileObject(env, entry.dexFile, &collector, &origin);
        if (dumped > 0 && keepName && !origin.empty()) {
            for (size_t k = before; k < images->size(); k++) {
                images->at(k).origin = origin;
            }
        }
        env->DeleteLocalRef(entry.dexFile);
    }
}

// ---------------------------------------------------------------- persistence

const char* modeName(int engine) {
    switch (engine) {
        case kEngineDefault: return "default";
        case kEngineData: return "data";
        default: return "pointer";
    }
}

bool canWriteDir(const std::string& dir) {
    const std::string probe = dir + OB_STR("/.w");
    const int fd = open(probe.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    const bool ok = write(fd, "1", 1) == 1;
    close(fd);
    unlink(probe.c_str());
    return ok;
}

int countOutputFiles() {
    int n = 0;
    if (g_outDir.empty()) return 0;
    DIR* dir = opendir(g_outDir.c_str());
    if (dir == nullptr) return 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        const std::string name = entry->d_name;
        if (name.size() > 4 && (name.compare(name.size() - 4, 4, OB_STR(".dex")) == 0
                || name.compare(name.size() - 4, 4, OB_STR(".bin")) == 0)) {
            ++n;
        }
    }
    closedir(dir);
    return n;
}

void clearOutputFiles() {
    if (g_outDir.empty()) return;
    DIR* dir = opendir(g_outDir.c_str());
    if (dir == nullptr) return;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        unlink((g_outDir + "/" + name).c_str());
    }
    closedir(dir);
    g_writtenSha.clear();
}

std::string outputDir(JNIEnv* env) {
    if (g_compat != 0) {
        // Legacy priority chain: shared storage root, then the target's
        // external files dir, then its internal files dir.
        const std::string legacy = std::string(OB_STR("/sdcard/DexDumper/")) + g_pkg;
        if (mkdirs(legacy) && canWriteDir(legacy)) {
            g_outDir = legacy;
            return legacy;
        }
        jobject ef = callObjectMethod1(env, g_ctx, OB_STR("getExternalFilesDir"),
                                       OB_STR("(Ljava/lang/String;)Ljava/io/File;"), jvalue{});
        if (ef != nullptr) {
            const std::string base = filePath(env, ef);
            env->DeleteLocalRef(ef);
            if (!base.empty()) {
                const std::string d = base + OB_STR("/DexDumper");
                if (mkdirs(d)) {
                    g_outDir = d;
                    return d;
                }
            }
        }
        jobject fi = callObjectMethod(env, g_ctx, OB_STR("getFilesDir"), OB_STR("()Ljava/io/File;"));
        if (fi != nullptr) {
            const std::string base = filePath(env, fi);
            env->DeleteLocalRef(fi);
            if (!base.empty()) {
                const std::string d = base + OB_STR("/DexDumper");
                if (mkdirs(d)) {
                    g_outDir = d;
                    return d;
                }
            }
        }
        g_outDir = legacy;
        return legacy;
    }
    jobject dir = callObjectMethod1(env, g_ctx, OB_STR("getExternalFilesDir"),
                                    OB_STR("(Ljava/lang/String;)Ljava/io/File;"), jvalue{});
    if (dir == nullptr) {
        dir = callObjectMethod(env, g_ctx, OB_STR("getFilesDir"), OB_STR("()Ljava/io/File;"));
    }
    if (dir == nullptr) return {};
    const std::string base = filePath(env, dir);
    env->DeleteLocalRef(dir);
    if (base.empty()) return {};
    const std::string out = base + OB_STR("/res_cache");
    if (!mkdirs(out)) return {};
    g_outDir = out;
    return out;
}

std::string safeName(const std::string& path) {
    if (path.empty()) return {};
    size_t slash = path.find_last_of('/');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    std::string out;
    for (char c : name) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
                || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        out.push_back(ok ? c : '_');
    }
    return out;
}

void persistImages(const std::string& dir, std::vector<Image>* images) {
    int saved = 0;
    unsigned seed = static_cast<unsigned>(time(nullptr) ^ getpid());
    if (g_compat != 0) {
        // Legacy layout: <mode>_<sha8>_<origin>.dex + manifest.txt.
        const std::string mode = modeName(g_engine);
        const std::string manifestPath = dir + OB_STR("/manifest.txt");
        std::string body;
        int idx = 0;
        for (Image& image : *images) {
            if (image.bytes.empty()) continue;
            repairDexHeader(&image.bytes);
            const std::string sha = sha1Hex(image.bytes.data(), image.bytes.size());
            if (sha.empty() || g_writtenSha.count(sha) != 0) continue;
            g_writtenSha.insert(sha);
            idx++;
            const std::string origin = ((g_flags & kFlagKeepName) != 0 && !image.origin.empty())
                    ? safeName(image.origin) : ("entry" + std::to_string(idx));
            const std::string name = mode + "_" + sha.substr(0, 8) + "_" + origin + ".dex";
            const std::string path = dir + "/" + name;
            if (pathExists(path)) continue;
            const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0) continue;
            if (writeAll(fd, image.bytes.data(), image.bytes.size())) {
                close(fd);
                ++saved;
                body += "#" + std::to_string(saved) + " " + name + " "
                        + std::to_string(image.bytes.size()) + " sha1=" + sha + "\n";
                usleep(50000 + static_cast<useconds_t>(rand_r(&seed) % 150000));
            } else {
                close(fd);
            }
        }
        std::string manifest;
        manifest += "package=" + g_pkg + "\n";
        manifest += "mode=" + mode + "\n";
        manifest += "dumped=" + std::to_string(saved) + "\n";
        manifest += body;
        const int fd = open(manifestPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            writeAll(fd, reinterpret_cast<const uint8_t*>(manifest.data()), manifest.size());
            close(fd);
        }
        vlog(OB_STR("mode=%s done, wrote %d dex"), mode.c_str(), saved);
        return;
    }
    const std::string indexPath = dir + OB_STR("/cache.idx");
    for (Image& image : *images) {
        if (image.bytes.empty()) continue;
        repairDexHeader(&image.bytes);
        const std::string sha = sha1Hex(image.bytes.data(), image.bytes.size());
        if (sha.empty() || g_writtenSha.count(sha) != 0) continue;
        g_writtenSha.insert(sha);
        const std::string name = std::string(OB_STR("res_")) + sha.substr(0, 8) + OB_STR(".bin");
        const std::string path = dir + "/" + name;
        if (pathExists(path)) continue;
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) continue;
        if (writeAll(fd, image.bytes.data(), image.bytes.size())) {
            close(fd);
            ++saved;
            std::string line = name + " " + std::to_string(image.bytes.size());
            if (!image.origin.empty()) {
                line += " " + safeName(image.origin);
            }
            line += "\n";
            appendFile(indexPath, line);
            // Jitter between writes so the I/O does not form a burst.
            usleep(50000 + static_cast<useconds_t>(rand_r(&seed) % 150000));
        } else {
            close(fd);
        }
    }
    vlog(OB_STR("saved %d"), saved);
}

// ---------------------------------------------------------------- worker

void runEngine(JNIEnv* env) {
    std::lock_guard<std::mutex> lock(g_runLock);
    g_tenv = env;
    if (g_ctx == nullptr) {
        vlog(OB_STR("engine without ctx"));
        return;
    }
    const std::string dir = outputDir(env);
    if (dir.empty()) {
        vlog(OB_STR("no output dir"));
        return;
    }
    vlog(OB_STR("out %s"), dir.c_str());
    std::vector<Image> images;
    collectImages(env, &images);
    persistImages(dir, &images);
    vlog(OB_STR("done items=%zu"), images.size());
}

void scheduleWorker();

// Watcher thread: polls for the Application object without relying on any
// Java-side deferred execution (main-looper posts proved unreliable on some
// framework builds).
void* appWatcherMain(void*) {
    JNIEnv* env = nullptr;
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
    g_tenv = env;
    jclass at = env->FindClass(OB_STR("android/app/ActivityThread"));
    if (env->ExceptionCheck() != JNI_FALSE || at == nullptr) {
        env->ExceptionClear();
        vlog(OB_STR("watcher: no class"));
        return nullptr;
    }
    const jmethodID currentApp = env->GetStaticMethodID(at, OB_STR("currentApplication"),
            OB_STR("()Landroid/app/Application;"));
    if (env->ExceptionCheck() != JNI_FALSE || currentApp == nullptr) {
        env->ExceptionClear();
        vlog(OB_STR("watcher: no method"));
        return nullptr;
    }
    for (int i = 0; i < 60 && g_ctx == nullptr; i++) {
        jobject app = env->CallStaticObjectMethod(at, currentApp);
        if (env->ExceptionCheck() != JNI_FALSE) env->ExceptionClear();
        if (app != nullptr) {
            if (g_ctx == nullptr) {
                g_ctx = env->NewGlobalRef(app);
                vlog(OB_STR("ctx via watcher"));
                scheduleWorker();
            }
            env->DeleteLocalRef(app);
            break;
        }
        if (i == 0) vlog(OB_STR("watcher: waiting"));
        struct timespec ts {2, 0};
        nanosleep(&ts, nullptr);
    }
    g_vm->DetachCurrentThread();
    return nullptr;
}

void startAppWatcher() {
    pthread_t thread;
    if (pthread_create(&thread, nullptr, appWatcherMain, nullptr) == 0) {
        pthread_detach(thread);
    }
}

void* workerMain(void*) {
    JNIEnv* env = nullptr;
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        __android_log_print(ANDROID_LOG_INFO, OB_STR("vc"), "%s", "attach thread fail");
        return nullptr;
    }
    g_tenv = env;
    // The engine does a lot of reflection; keep the local reference table
    // comfortable even though each helper frees its own references.
    env->EnsureLocalCapacity(256);
    unsigned seed = static_cast<unsigned>(
            time(nullptr) ^ static_cast<uintptr_t>(pthread_self()) ^ getpid());
    int delayMs = g_delayMinMs;
    if (g_delayMaxMs > g_delayMinMs) {
        delayMs = g_delayMinMs + rand_r(&seed) % (g_delayMaxMs - g_delayMinMs);
    }
    vlog(OB_STR("run in %ds"), delayMs / 1000);
    struct timespec ts {delayMs / 1000, (delayMs % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
    runEngine(env);
    g_vm->DetachCurrentThread();
    return nullptr;
}

void scheduleWorker() {
    bool expected = false;
    if (!g_workerScheduled.compare_exchange_strong(expected, true)) return;
    pthread_t thread;
    if (pthread_create(&thread, nullptr, workerMain, nullptr) == 0) {
        pthread_detach(thread);
    } else {
        g_workerScheduled.store(false);
    }
}

// ---------------------------------------------------------------- hooks

int cbKind(JNIEnv* env, jobject thiz) {
    jclass cls = env->GetObjectClass(thiz);
    const jfieldID field = env->GetFieldID(cls, OB_STR("kind"), OB_STR("I"));
    if (env->ExceptionCheck() != JNI_FALSE || field == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return -1;
    }
    const int kind = env->GetIntField(thiz, field);
    env->DeleteLocalRef(cls);
    return kind;
}

jobject firstArg(JNIEnv* env, jobject param) {
    jobject args = readField(env, param, OB_STR("args"));
    if (args == nullptr) return nullptr;
    const jobjectArray array = reinterpret_cast<jobjectArray>(args);
    if (env->GetArrayLength(array) < 1) {
        env->DeleteLocalRef(args);
        return nullptr;
    }
    jobject arg = env->GetObjectArrayElement(array, 0);
    env->DeleteLocalRef(args);
    return arg;
}

bool registerOne(JNIEnv* env, jclass cls, const char* name, const char* sig, void* fn) {
    JNINativeMethod method;
    method.name = strdup(name);
    method.signature = strdup(sig);
    method.fnPtr = fn;
    env->RegisterNatives(cls, &method, 1);
    const bool ok = env->ExceptionCheck() == JNI_FALSE;
    if (!ok) env->ExceptionClear();
    free(const_cast<char*>(method.name));
    free(const_cast<char*>(method.signature));
    return ok;
}

void JNICALL nativeOnApp(JNIEnv* env, jclass, jobject application) {
    g_tenv = env;
    if (application != nullptr && g_ctx == nullptr) {
        g_ctx = env->NewGlobalRef(application);
    }
    if (g_ctx != nullptr) {
        vlog(OB_STR("ctx via app ready"));
        scheduleWorker();
    }
}

void JNICALL nativeStart(JNIEnv* env, jclass clazz, jstring packageName, jint engine, jint flags,
                         jint compat, jint delayMinMs, jint delayMaxMs) {
    bool expected = false;
    if (!g_engineStarted.compare_exchange_strong(expected, true)) return;
    g_tenv = env;
    g_pkg = toCpp(env, packageName);
    g_engine = static_cast<int>(engine);
    g_flags = static_cast<unsigned>(flags);
    g_compat = static_cast<int>(compat);
    g_delayMinMs = static_cast<int>(delayMinMs);
    g_delayMaxMs = static_cast<int>(delayMaxMs);
    if (g_entryClass == nullptr) g_entryClass = reinterpret_cast<jclass>(env->NewGlobalRef(clazz));

    jclass bridge = env->FindClass(OB_STR("de/robv/android/xposed/XposedBridge"));
    if (env->ExceptionCheck() != JNI_FALSE || bridge == nullptr) {
        env->ExceptionClear();
        vlog(OB_STR("no bridge class"));
    } else {
        g_bridgeClass = reinterpret_cast<jclass>(env->NewGlobalRef(bridge));
        g_bridgeLog = env->GetStaticMethodID(g_bridgeClass, OB_STR("log"),
                                             OB_STR("(Ljava/lang/String;)V"));
        if (env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
            g_bridgeLog = nullptr;
        }
        env->DeleteLocalRef(bridge);
    }

    startAppWatcher();
    vlog(OB_STR("ready mode=%d flags=%u"), g_engine, g_flags);
}

void* dumpNowMain(void*) {
    JNIEnv* env = nullptr;
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
    g_tenv = env;
    runEngine(env);
    g_vm->DetachCurrentThread();
    return nullptr;
}

void JNICALL nativeDumpNow(JNIEnv* env, jclass) {
    g_tenv = env;
    vlog(OB_STR("runtime DUMP"));
    pthread_t thread;
    if (pthread_create(&thread, nullptr, dumpNowMain, nullptr) == 0) {
        pthread_detach(thread);
    }
}

void JNICALL nativeStatusLine(JNIEnv* env, jclass) {
    g_tenv = env;
    char line[512];
    snprintf(line, sizeof(line), "%d dex in %s", countOutputFiles(), g_outDir.c_str());
    env->NewStringUTF(line);
}

void JNICALL nativeClearOutput(JNIEnv* env, jclass) {
    g_tenv = env;
    clearOutputFiles();
    vlog(OB_STR("cleared output"));
}

void JNICALL nativeLogI(JNIEnv* env, jclass, jstring message) {
    g_tenv = env;
    const std::string text = toCpp(env, message);
    vlog("%s", text.c_str());
}

void JNICALL cbBefore(JNIEnv* env, jobject thiz, jobject param) {
    g_tenv = env;
    if (cbKind(env, thiz) == 1) {
        captureFromParam(env, param);
        std::lock_guard<std::mutex> lock(g_capMutex);
        if (!g_captured.empty()) {
            vlog(OB_STR("cap %zu"), g_captured.size());
        }
    }
}

void JNICALL cbAfter(JNIEnv* env, jobject thiz, jobject param) {
    g_tenv = env;
    const int kind = cbKind(env, thiz);
    if (kind == 0 || kind == 2) {
        // kind 0: Application#attach(Context) — ctx is args[0].
        // kind 2: Application#onCreate() — thisObject is the Application.
        jobject arg = kind == 0 ? firstArg(env, param)
                                : readField(env, param, OB_STR("thisObject"));
        if (arg != nullptr) {
            if (g_ctx == nullptr) g_ctx = env->NewGlobalRef(arg);
            env->DeleteLocalRef(arg);
        }
        if (g_ctx != nullptr) {
            vlog(OB_STR("ctx ok kind=%d, arm"), kind);
            scheduleWorker();
        } else {
            vlog(OB_STR("hook without ctx kind=%d"), kind);
        }
    } else if (kind == 1) {
        captureFromParam(env, param);
    }
}

}  // namespace

extern "C" __attribute__((visibility("default"))) jint JNI_OnLoad(JavaVM* vm, void*) {
    g_vm = vm;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;

    const jclass entryClass = env->FindClass(OB_STR("com/viz/uires/Entry"));
    if (env->ExceptionCheck() != JNI_FALSE || entryClass == nullptr) {
        env->ExceptionClear();
        __android_log_print(ANDROID_LOG_INFO, OB_STR("vc"), "%s", "onload: no entry class");
        return JNI_ERR;
    }
    const bool okEntry = registerOne(env, entryClass, OB_STR("nativeStart"),
                                     OB_STR("(Ljava/lang/String;IIIII)V"),
                                     reinterpret_cast<void*>(&nativeStart));
    const bool okDump = registerOne(env, entryClass, OB_STR("nativeDumpNow"),
                                    OB_STR("()V"),
                                    reinterpret_cast<void*>(&nativeDumpNow));
    const bool okStatus = registerOne(env, entryClass, OB_STR("nativeStatusLine"),
                                      OB_STR("()Ljava/lang/String;"),
                                      reinterpret_cast<void*>(&nativeStatusLine));
    const bool okClear = registerOne(env, entryClass, OB_STR("nativeClearOutput"),
                                     OB_STR("()V"),
                                     reinterpret_cast<void*>(&nativeClearOutput));
    const bool okLogI = registerOne(env, entryClass, OB_STR("nativeLogI"),
                                    OB_STR("(Ljava/lang/String;)V"),
                                    reinterpret_cast<void*>(&nativeLogI));
    const bool okApp = registerOne(env, entryClass, OB_STR("nativeOnApp"),
                                   OB_STR("(Ljava/lang/Object;)V"),
                                   reinterpret_cast<void*>(&nativeOnApp));
    env->DeleteLocalRef(entryClass);
    if (!okEntry || !okDump || !okStatus || !okClear || !okLogI) {
        __android_log_print(ANDROID_LOG_INFO, OB_STR("vc"), "onload: entry reg %d%d%d%d%d",
                            okEntry ? 1 : 0, okDump ? 1 : 0, okStatus ? 1 : 0,
                            okClear ? 1 : 0, okLogI ? 1 : 0);
    }

    const jclass cbClass = env->FindClass(OB_STR("com/viz/uires/Cb"));
    if (env->ExceptionCheck() != JNI_FALSE || cbClass == nullptr) {
        env->ExceptionClear();
        __android_log_print(ANDROID_LOG_INFO, OB_STR("vc"), "%s", "onload: no cb class");
        return okEntry ? JNI_VERSION_1_6 : JNI_ERR;
    }
    const bool okBefore = registerOne(env, cbClass, OB_STR("nBefore"),
                                      OB_STR("(Ljava/lang/Object;)V"),
                                      reinterpret_cast<void*>(&cbBefore));
    const bool okAfter = registerOne(env, cbClass, OB_STR("nAfter"),
                                     OB_STR("(Ljava/lang/Object;)V"),
                                     reinterpret_cast<void*>(&cbAfter));
    env->DeleteLocalRef(cbClass);
    if (!okBefore || !okAfter) {
        __android_log_print(ANDROID_LOG_INFO, OB_STR("vc"), "onload: cb reg %d%d",
                            okBefore ? 1 : 0, okAfter ? 1 : 0);
    }

    if (!okEntry || !okApp || !okBefore || !okAfter
            || !okDump || !okStatus || !okClear || !okLogI) return JNI_ERR;
    return JNI_VERSION_1_6;
}
