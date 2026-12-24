// onn_syncler_fel: Dolby Vision profile 7 FEL for Syncler's built-in ExoPlayer on the onn 4K Pro.
//
// Zygisk module, active only in com.syncler. It replaces the JNI natives of android.media.MediaCodec
// and does what Kodi FEL's AndroidFEL.cpp does around the base layer decoder:
//   configure:        video/dolby-vision with profile DvheDtb (P7) -> profile DvheSt (8.1, as Kodi on jarvis2)
//   first AU:         dvfp_probe -> dvfp_open(FEL) (or CONVERT for MEL / no module)
//   every AU:         dvfp_filter -> queue the result -> dvfp_commit(pts) / dvfp_drop
//   first 48 AUs:     24 fps and Syncler's auto refresh rate on -> ask for 23.976 Hz (display_mode.h)
//   flush:            dvfp_flush;  stop / reset / release: dvfp_close
// libdvfelplay (the released build) is read from the module dir before specialization and loaded from a memfd.
//
// GPL-2.0-or-later (it drives libdvfelplay, GPL-2.0-or-later).

#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

#include "zygisk.hpp"

#define TAG "SynclerFEL"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#include "display_mode.h"

static const char* kTargetPackage = "com.syncler";
static const char* kLibName = "libdvfelplay.so";

// ---- libdvfelplay API (include/dvfelplay.h, API version 1), resolved with dlsym ----
struct dvfp;
struct dvfp_rpu_info
{
  int has_rpu;
  int profile;
  int el_type;
  int has_el;
};
enum
{
  DVFP_EL_NONE = 0,
  DVFP_EL_MEL = 1,
  DVFP_EL_FEL = 2
};
enum
{
  DVFP_MODE_CONVERT = 0,
  DVFP_MODE_FEL = 1
};
struct dvfp_stats
{
  uint64_t composed, mapped_only, passthrough, no_el_skipped, el_decoded, el_inputs, el_outputs,
      el_overflow, no_crc_match, stale;
  double gpu_ms_avg, gpu_ms_max;
};

static struct
{
  int (*api_version)(void);
  const char* (*version)(void);
  int (*available)(void);
  const char* (*module_version)(char*, size_t);
  int (*probe)(const uint8_t*, size_t, dvfp_rpu_info*);
  dvfp* (*open)(int, int, int);
  void (*close)(dvfp*);
  int (*filter)(dvfp*, const uint8_t*, size_t, const uint8_t**, size_t*);
  void (*commit)(dvfp*, int64_t);
  void (*drop)(dvfp*);
  void (*flush)(dvfp*);
  void (*get_stats)(const dvfp*, dvfp_stats*);
} F;
static bool g_libOk = false;

// MediaCodecInfo.CodecProfileLevel
static const int kDvheDtb = 0x80; // profile 7
static const int kDvheSt = 0x100; // profile 8
static const int kBufferFlagCodecConfig = 2;
static const char* kHevcDecoder = "c2.amlogic.hevc.decoder";
static const char* kDvheDecoder = "c2.amlogic.dolby-vision.dvhe.decoder";

// ---- per MediaCodec state ----
struct CodecState
{
  jweak ref = nullptr;
  std::mutex lock;
  bool candidate = false; // configured as DV P7 with a surface, FEL library usable
  int width = 0, height = 0;
  int probes = 0;
  bool decided = false; // probed: handle opened or passthrough chosen
  dvfp* h = nullptr;
  FrameRateProbe rate;
  uint64_t queued = 0, filtered = 0, shrunk_bytes = 0, too_big = 0, drops = 0;
  // from native_setup / native_setCallback, for the P8 decoder swap
  std::string name;
  bool setupKnown = false, nameIsType = false;
  jint pid = -1, uid = -1;
  jobject callback = nullptr; // global ref
};

static std::mutex g_mapLock;
static std::vector<CodecState*> g_states;

static CodecState* findState(JNIEnv* env, jobject thiz, bool create)
{
  std::lock_guard<std::mutex> g(g_mapLock);
  for (CodecState* s : g_states)
    if (env->IsSameObject(s->ref, thiz))
      return s;
  if (!create)
    return nullptr;
  CodecState* s = new CodecState();
  s->ref = env->NewWeakGlobalRef(thiz);
  g_states.push_back(s);
  return s;
}

static void dropState(JNIEnv* env, jobject thiz)
{
  std::lock_guard<std::mutex> g(g_mapLock);
  for (size_t i = 0; i < g_states.size(); i++)
  {
    if (env->IsSameObject(g_states[i]->ref, thiz))
    {
      env->DeleteWeakGlobalRef(g_states[i]->ref);
      if (g_states[i]->callback)
        env->DeleteGlobalRef(g_states[i]->callback);
      delete g_states[i];
      g_states.erase(g_states.begin() + i);
      return;
    }
  }
}

static void closeHandleLocked(CodecState* s, const char* why)
{
  if (s->h)
  {
    dvfp_stats st{};
    F.get_stats(s->h, &st);
    LOGI("close (%s): queued %llu filtered %llu shrunk %llu B too_big %llu drops %llu | composed %llu "
         "mapped_only %llu passthrough %llu el_in %llu el_out %llu el_decoded %llu overflow %llu "
         "no_crc %llu stale %llu",
         why, (unsigned long long)s->queued, (unsigned long long)s->filtered,
         (unsigned long long)s->shrunk_bytes, (unsigned long long)s->too_big,
         (unsigned long long)s->drops, (unsigned long long)st.composed,
         (unsigned long long)st.mapped_only, (unsigned long long)st.passthrough,
         (unsigned long long)st.el_inputs, (unsigned long long)st.el_outputs,
         (unsigned long long)st.el_decoded, (unsigned long long)st.el_overflow,
         (unsigned long long)st.no_crc_match, (unsigned long long)st.stale);
    F.close(s->h);
    s->h = nullptr;
  }
  s->decided = false;
  s->probes = 0;
  s->rate.reset();
  s->queued = s->filtered = s->shrunk_bytes = s->too_big = s->drops = 0;
}

// ---- original natives ----
static void (*o_setup)(JNIEnv*, jobject, jstring, jboolean, jboolean, jint, jint);
static void (*o_setCallback)(JNIEnv*, jobject, jobject);
static void (*o_configure)(JNIEnv*, jobject, jobjectArray, jobjectArray, jobject, jobject, jobject, jint);
static void (*o_queueInputBuffer)(JNIEnv*, jobject, jint, jint, jint, jlong, jint);
static jobject (*o_getBuffer)(JNIEnv*, jobject, jboolean, jint);
static void (*o_flush)(JNIEnv*, jobject);
static void (*o_stop)(JNIEnv*, jobject);
static void (*o_reset)(JNIEnv*, jobject);
static void (*o_release)(JNIEnv*, jobject);

static std::string jstr(JNIEnv* env, jstring s)
{
  if (!s)
    return {};
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string r = c ? c : "";
  if (c)
    env->ReleaseStringUTFChars(s, c);
  return r;
}

static bool intValue(JNIEnv* env, jobject o, int* out)
{
  if (!o)
    return false;
  jclass ic = env->FindClass("java/lang/Integer");
  bool ok = env->IsInstanceOf(o, ic);
  if (ok)
  {
    jmethodID iv = env->GetMethodID(ic, "intValue", "()I");
    *out = env->CallIntMethod(o, iv);
  }
  env->DeleteLocalRef(ic);
  return ok;
}

static jobject newInteger(JNIEnv* env, int v)
{
  jclass ic = env->FindClass("java/lang/Integer");
  jmethodID vo = env->GetStaticMethodID(ic, "valueOf", "(I)Ljava/lang/Integer;");
  jobject r = env->CallStaticObjectMethod(ic, vo, v);
  env->DeleteLocalRef(ic);
  return r;
}

static void h_setup(JNIEnv* env, jobject thiz, jstring name, jboolean nameIsType, jboolean encoder,
                    jint pid, jint uid)
{
  o_setup(env, thiz, name, nameIsType, encoder, pid, uid);
  if (env->ExceptionCheck() || encoder)
    return;
  std::string n = jstr(env, name);
  if (n.rfind("video/", 0) != 0 && n.find("amlogic") == std::string::npos)
    return; // only video decoders by name/type are of interest
  CodecState* s = findState(env, thiz, true);
  std::lock_guard<std::mutex> g(s->lock);
  s->name = n;
  s->nameIsType = nameIsType;
  s->pid = pid;
  s->uid = uid;
  s->setupKnown = true;
}

static void h_setCallback(JNIEnv* env, jobject thiz, jobject cb)
{
  o_setCallback(env, thiz, cb);
  if (env->ExceptionCheck())
    return;
  CodecState* s = findState(env, thiz, false);
  if (!s)
    return;
  std::lock_guard<std::mutex> g(s->lock);
  if (s->callback)
    env->DeleteGlobalRef(s->callback);
  s->callback = cb ? env->NewGlobalRef(cb) : nullptr;
}

// Syncler's ExoPlayer gives a DV profile 8 stream to the plain HEVC decoder when the display reports no Dolby
// Vision (LLDV: HDR10 only), so the DV core is off (HDR10 base layer). Swap the codec for the dvhe decoder
// before configure (as Kodi FEL item 6 on jarvis2). Returns true when the codec was swapped.
static bool swapToDvhe(JNIEnv* env, jobject thiz, CodecState* s)
{
  o_release(env, thiz);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    LOGE("P8 swap: release failed");
    return false;
  }
  jstring dv = env->NewStringUTF(kDvheDecoder);
  o_setup(env, thiz, dv, JNI_FALSE, JNI_FALSE, s->pid, s->uid);
  env->DeleteLocalRef(dv);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    LOGE("P8 swap: %s setup failed, back to %s", kDvheDecoder, s->name.c_str());
    jstring orig = env->NewStringUTF(s->name.c_str());
    o_setup(env, thiz, orig, s->nameIsType, JNI_FALSE, s->pid, s->uid);
    env->DeleteLocalRef(orig);
    if (s->callback && !env->ExceptionCheck())
      o_setCallback(env, thiz, s->callback);
    return false;
  }
  if (s->callback)
    o_setCallback(env, thiz, s->callback);
  if (env->ExceptionCheck())
  {
    env->ExceptionClear();
    LOGE("P8 swap: setCallback failed");
  }
  s->name = kDvheDecoder;
  s->nameIsType = false;
  return true;
}

static void h_configure(JNIEnv* env, jobject thiz, jobjectArray keys, jobjectArray values,
                        jobject surface, jobject crypto, jobject descrambler, jint flags)
{
  std::string mime;
  int profile = -1, width = 0, height = 0, profileIdx = -1, mimeIdx = -1;
  jsize n = keys ? env->GetArrayLength(keys) : 0;
  for (jsize i = 0; i < n; i++)
  {
    jstring k = (jstring)env->GetObjectArrayElement(keys, i);
    std::string key = jstr(env, k);
    env->DeleteLocalRef(k);
    jobject v = env->GetObjectArrayElement(values, i);
    if (key == "mime" && v)
    {
      mime = jstr(env, (jstring)v);
      mimeIdx = i;
    }
    else if (key == "profile")
    {
      intValue(env, v, &profile);
      profileIdx = i;
    }
    else if (key == "width")
      intValue(env, v, &width);
    else if (key == "height")
      intValue(env, v, &height);
    if (v)
      env->DeleteLocalRef(v);
  }

  bool encoder = (flags & 1) != 0; // CONFIGURE_FLAG_ENCODE
  if (g_libOk && !encoder && mime == "video/hevc" && profile == kDvheSt && surface && !crypto &&
      mimeIdx >= 0)
  {
    CodecState* s = findState(env, thiz, false);
    bool swapped = false;
    if (s)
    {
      std::lock_guard<std::mutex> g(s->lock);
      if (s->setupKnown && s->name == kHevcDecoder)
        swapped = swapToDvhe(env, thiz, s);
    }
    LOGI("configure video/hevc with DV profile 8 (%dx%d): %s", width, height,
         swapped ? "swapped to the dvhe decoder" : "swap not possible, HDR10 base layer");
    if (swapped)
    {
      jstring dvMime = env->NewStringUTF("video/dolby-vision");
      env->SetObjectArrayElement(values, mimeIdx, dvMime);
      env->DeleteLocalRef(dvMime);
      mime = "video/dolby-vision";
    }
    o_configure(env, thiz, keys, values, surface, crypto, descrambler, flags);
    return;
  }
  if (mime == "video/dolby-vision" && !encoder)
  {
    CodecState* s = findState(env, thiz, true);
    std::lock_guard<std::mutex> g(s->lock);
    closeHandleLocked(s, "reconfigure");
    s->width = width;
    s->height = height;
    s->candidate = g_libOk && profile == kDvheDtb && surface && !crypto;
    LOGI("configure %s profile 0x%x %dx%d surface %d crypto %d -> %s", mime.c_str(), profile, width,
         height, surface != nullptr, crypto != nullptr,
         s->candidate ? "P7: FEL/convert path, profile -> DvheSt" : "untouched");
    if (s->candidate && profileIdx >= 0)
    {
      jobject p = newInteger(env, kDvheSt);
      env->SetObjectArrayElement(values, profileIdx, p);
      env->DeleteLocalRef(p);
    }
  }
  else if (!mime.empty() && mime.rfind("video/", 0) == 0)
  {
    LOGI("configure %s profile 0x%x %dx%d: not DV, untouched", mime.c_str(), profile, width, height);
  }
  o_configure(env, thiz, keys, values, surface, crypto, descrambler, flags);
}

// first access units: decide FEL / convert / passthrough
static void decideLocked(CodecState* s, const uint8_t* data, size_t size)
{
  dvfp_rpu_info info{};
  if (F.probe(data, size, &info) != 0 || !info.has_rpu)
  {
    if (++s->probes >= 30)
    {
      LOGW("no RPU in the first %d access units: passthrough", s->probes);
      s->decided = true;
    }
    return;
  }
  s->decided = true;
  LOGI("probe: profile %d el_type %d has_el %d (after %d tries)", info.profile, info.el_type,
       info.has_el, s->probes + 1);
  if (info.profile != 7)
  {
    LOGI("not profile 7: passthrough");
    return;
  }
  if (info.el_type == DVFP_EL_FEL && F.available() == 1)
  {
    s->h = F.open(s->width, s->height, DVFP_MODE_FEL);
    if (s->h)
    {
      char mv[64];
      LOGI("FEL on: %dx%d, libdvfelplay %s, dvfel %s", s->width, s->height, F.version(),
           F.module_version(mv, sizeof mv));
      return;
    }
    LOGW("dvfp_open FEL failed, converting to 8.1 instead");
  }
  else
  {
    LOGI("%s: converting to 8.1", info.el_type == DVFP_EL_FEL ? "FEL but dvfel unavailable" : "MEL");
  }
  s->h = F.open(s->width, s->height, DVFP_MODE_CONVERT);
  if (!s->h)
    LOGE("dvfp_open CONVERT failed: passthrough (raw P7 RPU)");
}

static void h_queueInputBuffer(JNIEnv* env, jobject thiz, jint index, jint offset, jint size,
                               jlong ptsUs, jint flags)
{
  CodecState* s = findState(env, thiz, false);
  if (!s || !s->candidate || size <= 0 || (flags & kBufferFlagCodecConfig))
  {
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  std::lock_guard<std::mutex> g(s->lock);
  jobject bb = o_getBuffer(env, thiz, JNI_TRUE, index);
  if (env->ExceptionCheck() || !bb)
  {
    env->ExceptionClear();
    LOGW("getBuffer(%d) failed", index);
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  uint8_t* base = (uint8_t*)env->GetDirectBufferAddress(bb);
  jlong cap = env->GetDirectBufferCapacity(bb);
  env->DeleteLocalRef(bb);
  if (!base || offset < 0 || (jlong)offset + size > cap)
  {
    LOGW("bad buffer %p cap %lld off %d size %d", base, (long long)cap, offset, size);
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  uint8_t* data = base + offset;

  if (!s->decided)
    decideLocked(s, data, size);
  if (!s->h)
  {
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }

  const uint8_t* out = nullptr;
  size_t outSize = 0;
  if (F.filter(s->h, data, size, &out, &outSize) != 0 || !out || !outSize)
  {
    F.drop(s->h);
    s->drops++;
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  if ((jlong)offset + (jlong)outSize > cap)
  {
    // never seen; the filtered AU (EL removed) is smaller than the input
    s->too_big++;
    F.drop(s->h);
    LOGW("filtered AU %zu B > capacity %lld: queued unfiltered", outSize, (long long)cap - offset);
    o_queueInputBuffer(env, thiz, index, offset, size, ptsUs, flags);
    return;
  }
  if (out != data)
    memmove(data, out, outSize);
  o_queueInputBuffer(env, thiz, index, offset, (jint)outSize, ptsUs, flags);
  if (env->ExceptionCheck())
  {
    F.drop(s->h);
    s->drops++;
    return; // the exception goes to the caller
  }
  F.commit(s->h, ptsUs);
  float fps = 0;
  if (s->rate.add(ptsUs, &fps))
  {
    LOGI("stream is %.2f fps", fps);
    if (isFilmRate(fps))
      display_mode::request();
  }
  s->queued++;
  s->filtered++;
  if ((size_t)size > outSize)
    s->shrunk_bytes += size - outSize;
  if (s->queued == 1 || s->queued % 2400 == 0)
    LOGI("queued %llu (AU %d -> %zu B, pts %lld)", (unsigned long long)s->queued, size, outSize,
         (long long)ptsUs);
}

static void h_flush(JNIEnv* env, jobject thiz)
{
  CodecState* s = findState(env, thiz, false);
  if (s)
  {
    std::lock_guard<std::mutex> g(s->lock);
    if (s->h)
    {
      LOGI("flush (queued %llu)", (unsigned long long)s->queued);
      F.flush(s->h);
    }
  }
  o_flush(env, thiz);
}

static void closeFor(JNIEnv* env, jobject thiz, const char* why, bool forget)
{
  CodecState* s = findState(env, thiz, false);
  if (!s)
    return;
  {
    std::lock_guard<std::mutex> g(s->lock);
    closeHandleLocked(s, why);
    s->candidate = false;
  }
  if (forget)
    dropState(env, thiz);
}

static void h_stop(JNIEnv* env, jobject thiz)
{
  o_stop(env, thiz); // decoder first: no more output into the FEL path
  closeFor(env, thiz, "stop", false);
}

static void h_reset(JNIEnv* env, jobject thiz)
{
  o_reset(env, thiz);
  closeFor(env, thiz, "reset", false);
}

static void h_release(JNIEnv* env, jobject thiz)
{
  o_release(env, thiz);
  closeFor(env, thiz, "release", true);
}

// ---- library loading ----
static std::vector<uint8_t> g_libBytes;

static bool readLib(int dirfd)
{
  int fd = openat(dirfd, kLibName, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return false;
  struct stat st;
  bool ok = fstat(fd, &st) == 0 && st.st_size > 0;
  if (ok)
  {
    g_libBytes.resize(st.st_size);
    size_t got = 0;
    while (got < g_libBytes.size())
    {
      ssize_t r = read(fd, g_libBytes.data() + got, g_libBytes.size() - got);
      if (r <= 0)
        break;
      got += r;
    }
    ok = got == g_libBytes.size();
  }
  close(fd);
  if (!ok)
    g_libBytes.clear();
  return ok;
}

template <typename T>
static bool sym(void* h, const char* name, T* out)
{
  *out = (T)dlsym(h, name);
  if (!*out)
    LOGE("missing %s", name);
  return *out != nullptr;
}

static bool loadLib()
{
  if (g_libBytes.empty())
  {
    LOGE("%s not read from the module dir", kLibName);
    return false;
  }
  int mfd = (int)syscall(__NR_memfd_create, kLibName, 1 /* MFD_CLOEXEC */);
  if (mfd < 0)
  {
    LOGE("memfd_create failed");
    return false;
  }
  size_t done = 0;
  while (done < g_libBytes.size())
  {
    ssize_t w = write(mfd, g_libBytes.data() + done, g_libBytes.size() - done);
    if (w <= 0)
      break;
    done += w;
  }
  std::vector<uint8_t>().swap(g_libBytes);
  android_dlextinfo ext{};
  ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
  ext.library_fd = mfd;
  void* h = android_dlopen_ext(kLibName, RTLD_NOW, &ext);
  close(mfd);
  if (!h)
  {
    LOGE("dlopen %s: %s", kLibName, dlerror());
    return false;
  }
  bool ok = sym(h, "dvfp_api_version", &F.api_version) && sym(h, "dvfp_version", &F.version) &&
            sym(h, "dvfp_available", &F.available) &&
            sym(h, "dvfp_module_version", &F.module_version) && sym(h, "dvfp_probe", &F.probe) &&
            sym(h, "dvfp_open", &F.open) && sym(h, "dvfp_close", &F.close) &&
            sym(h, "dvfp_filter", &F.filter) && sym(h, "dvfp_commit", &F.commit) &&
            sym(h, "dvfp_drop", &F.drop) && sym(h, "dvfp_flush", &F.flush) &&
            sym(h, "dvfp_get_stats", &F.get_stats);
  if (ok && F.api_version() != 1)
  {
    LOGE("libdvfelplay API %d, need 1", F.api_version());
    ok = false;
  }
  if (ok)
  {
    char mv[64];
    LOGI("libdvfelplay %s loaded, dvfel module '%s', available %d", F.version(),
         F.module_version(mv, sizeof mv), F.available());
  }
  return ok;
}

// ---- Zygisk ----
class SynclerFel : public zygisk::ModuleBase
{
public:
  void onLoad(zygisk::Api* api, JNIEnv* env) override
  {
    api_ = api;
    env_ = env;
  }

  void preAppSpecialize(zygisk::AppSpecializeArgs* args) override
  {
    std::string name = jstr(env_, args->nice_name);
    target_ = name == kTargetPackage;
    if (!target_)
    {
      api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
      return;
    }
    int dirfd = api_->getModuleDir();
    if (dirfd < 0 || !readLib(dirfd))
      LOGE("cannot read %s from the module dir", kLibName);
    if (dirfd >= 0)
      close(dirfd);
  }

  void postAppSpecialize(const zygisk::AppSpecializeArgs*) override
  {
    if (!target_)
      return;
#if defined(__arm__)
    g_libOk = loadLib();
#else
    LOGW("64-bit process: libdvfelplay is 32-bit only, FEL off");
    g_libOk = false;
#endif
    if (!g_libOk)
      return; // leave MediaCodec alone
    JNINativeMethod m[] = {
        {"native_configure",
         "([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;Landroid/media/MediaCrypto;"
         "Landroid/os/IHwBinder;I)V",
         (void*)h_configure},
        {"native_queueInputBuffer", "(IIIJI)V", (void*)h_queueInputBuffer},
        {"getBuffer", "(ZI)Ljava/nio/ByteBuffer;", nullptr},
        {"native_flush", "()V", (void*)h_flush},
        {"native_stop", "()V", (void*)h_stop},
        {"native_reset", "()V", (void*)h_reset},
        {"native_release", "()V", (void*)h_release},
    };
    // getBuffer: a pass-through hook, only to get the original pointer (used to reach the input buffer)
    JNINativeMethod get[] = {{"getBuffer", "(ZI)Ljava/nio/ByteBuffer;", (void*)h_getBufferProbe}};
    api_->hookJniNativeMethods(env_, "android/media/MediaCodec", get, 1);
    o_getBuffer = (jobject(*)(JNIEnv*, jobject, jboolean, jint))get[0].fnPtr;
    if (!o_getBuffer)
    {
      LOGE("MediaCodec.getBuffer native not found: not hooking");
      g_libOk = false;
      return;
    }

    JNINativeMethod hooks[] = {m[0], m[1], m[3], m[4], m[5], m[6],
                               {"native_setup", "(Ljava/lang/String;ZZII)V", (void*)h_setup},
                               {"native_setCallback", "(Landroid/media/MediaCodec$Callback;)V",
                                (void*)h_setCallback}};
    display_mode::init(env_);
    api_->hookJniNativeMethods(env_, "android/media/MediaCodec", hooks, 8);
    o_setup = (decltype(o_setup))hooks[6].fnPtr;
    o_setCallback = (decltype(o_setCallback))hooks[7].fnPtr;
    o_configure = (decltype(o_configure))hooks[0].fnPtr;
    o_queueInputBuffer = (decltype(o_queueInputBuffer))hooks[1].fnPtr;
    o_flush = (decltype(o_flush))hooks[2].fnPtr;
    o_stop = (decltype(o_stop))hooks[3].fnPtr;
    o_reset = (decltype(o_reset))hooks[4].fnPtr;
    o_release = (decltype(o_release))hooks[5].fnPtr;
    bool all = o_configure && o_queueInputBuffer && o_flush && o_stop && o_reset && o_release &&
               o_setup && o_setCallback;
    LOGI("MediaCodec hooks %s (configure %p queue %p flush %p stop %p reset %p release %p)",
         all ? "installed" : "INCOMPLETE", hooks[0].fnPtr, hooks[1].fnPtr, hooks[2].fnPtr,
         hooks[3].fnPtr, hooks[4].fnPtr, hooks[5].fnPtr);
    if (!all)
      g_libOk = false; // configure (if hooked) then never marks a codec as candidate
  }

private:
  static jobject h_getBufferProbe(JNIEnv* env, jobject thiz, jboolean input, jint index)
  {
    return o_getBuffer(env, thiz, input, index);
  }
  zygisk::Api* api_ = nullptr;
  JNIEnv* env_ = nullptr;
  bool target_ = false;
};

REGISTER_ZYGISK_MODULE(SynclerFel)
