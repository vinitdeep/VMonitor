#include <jni.h>

#include <string>

#include "engine.h"

using vmon::Engine;

namespace {
Engine* eng(jlong h) { return reinterpret_cast<Engine*>(h); }
std::string str(JNIEnv* env, jstring s) {
  if (!s) return {};
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string out(c ? c : "");
  if (c) env->ReleaseStringUTFChars(s, c);
  return out;
}
}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL Java_com_vmonitor_app_NativeEngine_nativeCreate(JNIEnv*, jobject) {
  return reinterpret_cast<jlong>(new Engine());
}

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeDestroy(JNIEnv*, jobject, jlong h) { delete eng(h); }

JNIEXPORT jboolean JNICALL Java_com_vmonitor_app_NativeEngine_nativeStart(JNIEnv* env, jobject, jlong h, jstring host,
                                                                          jint port, jint localPort, jstring name) {
  return eng(h)->start(str(env, host), port, localPort, str(env, name)) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeStop(JNIEnv*, jobject, jlong h) { eng(h)->stop(); }

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeSetVolumeDb(JNIEnv*, jobject, jlong h, jfloat db) {
  eng(h)->setVolumeDb(db);
}

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeSetMuted(JNIEnv*, jobject, jlong h, jboolean m) {
  eng(h)->setMuted(m == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeSetLatencyMode(JNIEnv*, jobject, jlong h, jint mode) {
  eng(h)->setLatencyMode(mode);
}

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeSetOutputRoute(JNIEnv*, jobject, jlong h, jint route) {
  eng(h)->setOutputRoute(route);
}

JNIEXPORT void JNICALL Java_com_vmonitor_app_NativeEngine_nativeGetStats(JNIEnv* env, jobject, jlong h,
                                                                         jdoubleArray out) {
  const jsize n = env->GetArrayLength(out);
  double buf[vmon::kStCount];
  eng(h)->getStats(buf, vmon::kStCount);
  env->SetDoubleArrayRegion(out, 0, n < vmon::kStCount ? n : vmon::kStCount, buf);
}

JNIEXPORT jstring JNICALL Java_com_vmonitor_app_NativeEngine_nativeLastError(JNIEnv* env, jobject, jlong h) {
  return env->NewStringUTF(eng(h)->lastError().c_str());
}

}  // extern "C"
