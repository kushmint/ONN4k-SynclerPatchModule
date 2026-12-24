// Asks Android for the film refresh rate, as Syncler's own AFR does (preferredDisplayModeId on the player's
// window, so it ends with the player). Syncler finds the frame rate by opening the link a second time with
// ffprobe, which can take long or fail; the display stays at 60 Hz until then. Only done when Syncler's own
// "Enable auto refresh rate" setting is on.
//
// Window calls need the main thread: init() runs on it before the app's own Looper exists, and the Looper made
// later takes over the native one prepared here. request() can come from any thread.
#pragma once
#include <android/looper.h>
#include <jni.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "frame_rate.h"

namespace display_mode
{
static JavaVM* g_vm = nullptr;
static int g_fd = -1;

static bool failed(JNIEnv* env, const char* what)
{
  if (!env->ExceptionCheck())
    return false;
  env->ExceptionClear();
  LOGW("film rate: %s failed", what);
  return true;
}

static jobject call(JNIEnv* env, jobject o, const char* name, const char* sig)
{
  jclass c = env->GetObjectClass(o);
  jmethodID m = env->GetMethodID(c, name, sig);
  if (failed(env, name))
    return nullptr;
  jobject r = env->CallObjectMethod(o, m);
  return failed(env, name) ? nullptr : r;
}

static jobject field(JNIEnv* env, jobject o, const char* name, const char* sig)
{
  jfieldID f = env->GetFieldID(env->GetObjectClass(o), name, sig);
  return failed(env, name) ? nullptr : env->GetObjectField(o, f);
}

// The resumed (not paused) activity, from ActivityThread.mActivities.
static jobject currentActivity(JNIEnv* env)
{
  jclass at = env->FindClass("android/app/ActivityThread");
  if (failed(env, "ActivityThread"))
    return nullptr;
  jmethodID cur = env->GetStaticMethodID(at, "currentActivityThread", "()Landroid/app/ActivityThread;");
  if (failed(env, "currentActivityThread"))
    return nullptr;
  jobject thread = env->CallStaticObjectMethod(at, cur);
  if (failed(env, "currentActivityThread") || !thread)
    return nullptr;
  jobject map = field(env, thread, "mActivities", "Landroid/util/ArrayMap;");
  if (!map)
    return nullptr;
  jobject values = call(env, map, "values", "()Ljava/util/Collection;");
  if (!values)
    return nullptr;
  jobjectArray recs = (jobjectArray)call(env, values, "toArray", "()[Ljava/lang/Object;");
  if (!recs)
    return nullptr;
  for (jsize i = 0; i < env->GetArrayLength(recs); i++)
  {
    jobject rec = env->GetObjectArrayElement(recs, i);
    jfieldID paused = env->GetFieldID(env->GetObjectClass(rec), "paused", "Z");
    if (failed(env, "paused"))
      return nullptr;
    if (env->GetBooleanField(rec, paused))
      continue;
    return field(env, rec, "activity", "Landroid/app/Activity;");
  }
  return nullptr;
}

static float modeRate(JNIEnv* env, jobject mode)
{
  float r = env->CallFloatMethod(mode, env->GetMethodID(env->GetObjectClass(mode), "getRefreshRate", "()F"));
  return failed(env, "getRefreshRate") ? 0.f : r;
}

static int modeInt(JNIEnv* env, jobject mode, const char* name)
{
  int r = env->CallIntMethod(mode, env->GetMethodID(env->GetObjectClass(mode), name, "()I"));
  return failed(env, name) ? -1 : r;
}

// Syncler's "Enable auto refresh rate" setting, through its own SharedPreferences so a change counts at the next
// play. Off by default in Syncler; anything unreadable counts as off.
static bool synclerAfrOn(JNIEnv* env, jobject context)
{
  jmethodID get = env->GetMethodID(env->GetObjectClass(context), "getSharedPreferences",
                                   "(Ljava/lang/String;I)Landroid/content/SharedPreferences;");
  if (failed(env, "getSharedPreferences"))
    return false;
  jobject prefs = env->CallObjectMethod(context, get, env->NewStringUTF("global_user_preferences"), 0);
  if (failed(env, "getSharedPreferences") || !prefs)
    return false;
  jmethodID getBool = env->GetMethodID(env->GetObjectClass(prefs), "getBoolean", "(Ljava/lang/String;Z)Z");
  if (failed(env, "getBoolean"))
    return false;
  jstring key = env->NewStringUTF("shared_pref_tag_is_exo_player_auto_frame_rate_matching_enabled");
  const jboolean on = env->CallBooleanMethod(prefs, getBool, key, JNI_FALSE);
  return !failed(env, "getBoolean") && on;
}

static void apply(JNIEnv* env)
{
  jobject act = currentActivity(env);
  if (!act)
  {
    LOGW("film rate: no player window");
    return;
  }
  if (!synclerAfrOn(env, act))
  {
    LOGI("film rate: auto refresh rate is off in Syncler, display left alone");
    return;
  }
  jobject window = call(env, act, "getWindow", "()Landroid/view/Window;");
  jobject decor = window ? call(env, window, "getDecorView", "()Landroid/view/View;") : nullptr;
  jobject display = decor ? call(env, decor, "getDisplay", "()Landroid/view/Display;") : nullptr;
  jobject attrs =
      window ? call(env, window, "getAttributes", "()Landroid/view/WindowManager$LayoutParams;") : nullptr;
  jobject now = display ? call(env, display, "getMode", "()Landroid/view/Display$Mode;") : nullptr;
  jobjectArray modes =
      display ? (jobjectArray)call(env, display, "getSupportedModes", "()[Landroid/view/Display$Mode;") : nullptr;
  if (!attrs || !now || !modes)
  {
    LOGW("film rate: no display information");
    return;
  }
  jfieldID pref = env->GetFieldID(env->GetObjectClass(attrs), "preferredDisplayModeId", "I");
  if (failed(env, "preferredDisplayModeId"))
    return;
  if (env->GetIntField(attrs, pref) != 0)
  {
    LOGI("film rate: Syncler already chose display mode %d", env->GetIntField(attrs, pref));
    return;
  }
  const float rate = modeRate(env, now);
  if (pickFilmMode(&rate, 1) == 0)
  {
    LOGI("film rate: display already at %.3f Hz", rate);
    return;
  }
  const int w = modeInt(env, now, "getPhysicalWidth"), h = modeInt(env, now, "getPhysicalHeight");
  float rates[64];
  int ids[64], n = 0;
  for (jsize i = 0; i < env->GetArrayLength(modes) && n < 64; i++)
  {
    jobject m = env->GetObjectArrayElement(modes, i);
    if (modeInt(env, m, "getPhysicalWidth") == w && modeInt(env, m, "getPhysicalHeight") == h)
    {
      rates[n] = modeRate(env, m);
      ids[n++] = modeInt(env, m, "getModeId");
    }
    env->DeleteLocalRef(m);
  }
  const int best = pickFilmMode(rates, n);
  if (best < 0 || ids[best] <= 0)
  {
    LOGI("film rate: display has no 24 Hz mode at %dx%d", w, h);
    return;
  }
  env->SetIntField(attrs, pref, ids[best]);
  jmethodID set = env->GetMethodID(env->GetObjectClass(window), "setAttributes",
                                   "(Landroid/view/WindowManager$LayoutParams;)V");
  if (failed(env, "setAttributes"))
    return;
  env->CallVoidMethod(window, set, attrs);
  if (!failed(env, "setAttributes"))
    LOGI("film rate: display %.3f -> %.3f Hz (mode %d)", rate, rates[best], ids[best]);
}

static int onRequest(int fd, int, void*)
{
  uint64_t v;
  if (read(fd, &v, sizeof v) != (ssize_t)sizeof v)
    return 1;
  JNIEnv* env = nullptr;
  if (g_vm->GetEnv((void**)&env, JNI_VERSION_1_6) != JNI_OK || env->PushLocalFrame(96) != 0)
    return 1;
  apply(env);
  env->PopLocalFrame(nullptr);
  return 1; // keep listening
}

static void init(JNIEnv* env)
{
  ALooper* looper = ALooper_prepare(0);
  int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (!looper || fd < 0 || env->GetJavaVM(&g_vm) != JNI_OK ||
      ALooper_addFd(looper, fd, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, onRequest, nullptr) != 1)
  {
    LOGW("film rate: no main looper, Syncler's own AFR only");
    if (fd >= 0)
      close(fd);
    return;
  }
  g_fd = fd;
}

static void request()
{
  const uint64_t one = 1;
  if (g_fd >= 0 && write(g_fd, &one, sizeof one) != (ssize_t)sizeof one)
    LOGW("film rate: request not sent");
}
} // namespace display_mode
