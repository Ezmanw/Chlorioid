// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Android glue: runs the virtio-gpu backend on a thread inside the app and
 * presents the guest scanout on a Surface (the VM's fullscreen view).
 */
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gpu_core.h"
#include "input_core.h"
#include "vsock_core.h"
#include "net_core.h"
#include "standard-headers/linux/virtio_gpu.h"

#define TAG "SodioidGpu"

static pthread_mutex_t win_lock = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *window;
static JavaVM *jvm;
static jobject listener;		/* Engine, for log lines */
static int listen_fd = -1;
static volatile unsigned long frames;

static void sink_log(void *ctx, const char *msg)
{
	JNIEnv *env;
	bool attached = false;

	__android_log_print(ANDROID_LOG_INFO, TAG, "%s", msg);
	if (!jvm || !listener)
		return;
	if ((*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
		if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) != JNI_OK)
			return;
		attached = true;
	}
	jclass c = (*env)->GetObjectClass(env, listener);
	jmethodID m = (*env)->GetMethodID(env, c, "onGpuLog", "(Ljava/lang/String;)V");
	jstring s = (*env)->NewStringUTF(env, msg);
	(*env)->CallVoidMethod(env, listener, m, s);
	(*env)->DeleteLocalRef(env, s);
	(*env)->DeleteLocalRef(env, c);
	if (attached)
		(*jvm)->DetachCurrentThread(jvm);
}

static void sink_present(void *ctx, const void *pixels, uint32_t w, uint32_t h,
			 int32_t stride, uint32_t fmt)
{
	ANativeWindow_Buffer buf;
	bool bgr = fmt == VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM ||
		   fmt == VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
	uint32_t y, x;

	frames++;
	pthread_mutex_lock(&win_lock);
	if (!window) {
		pthread_mutex_unlock(&win_lock);
		return;
	}
	ANativeWindow_setBuffersGeometry(window, w, h, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM);
	if (ANativeWindow_lock(window, &buf, NULL) == 0) {
		uint32_t cw = w < (uint32_t)buf.width ? w : (uint32_t)buf.width;
		uint32_t ch = h < (uint32_t)buf.height ? h : (uint32_t)buf.height;

		for (y = 0; y < ch; y++) {
			const uint8_t *s = (const uint8_t *)pixels + (ptrdiff_t)y * stride;
			uint8_t *d = (uint8_t *)buf.bits + (size_t)y * buf.stride * 4;

			if (!bgr) {
				memcpy(d, s, (size_t)cw * 4);
				continue;
			}
			for (x = 0; x < cw; x++) {
				d[x * 4 + 0] = s[x * 4 + 2];
				d[x * 4 + 1] = s[x * 4 + 1];
				d[x * 4 + 2] = s[x * 4 + 0];
				d[x * 4 + 3] = 0xff;
			}
		}
		ANativeWindow_unlockAndPost(window);
	}
	pthread_mutex_unlock(&win_lock);
}

static const struct gpu_sink sink = {
	.present = sink_present,
	.log = sink_log,
};

struct serve_args {
	uint32_t w, h;
};

static void *serve_thread(void *p)
{
	struct serve_args *a = p;

	gpu_serve(listen_fd, a->w, a->h, &sink);
	free(a);
	return NULL;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
	jvm = vm;
	return JNI_VERSION_1_6;
}

/* Listen on the socket and serve in the background. Returns 0 or -errno. */
JNIEXPORT jint JNICALL
Java_dev_sodioid_Gpu_nativeStart(JNIEnv *env, jclass cls, jobject engine,
				 jstring path, jint w, jint h, jboolean allow3d)
{
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	struct serve_args *a;
	pthread_t t;

	if (listener)
		(*env)->DeleteGlobalRef(env, listener);
	listener = (*env)->NewGlobalRef(env, engine);
	if (listen_fd >= 0)
		close(listen_fd);
	listen_fd = gpu_listen(p);
	(*env)->ReleaseStringUTFChars(env, path, p);
	if (listen_fd < 0)
		return listen_fd;
	gpu_allow_3d(allow3d);
	a = malloc(sizeof(*a));
	a->w = w;
	a->h = h;
	pthread_create(&t, NULL, serve_thread, a);
	pthread_detach(t);
	return 0;
}

JNIEXPORT void JNICALL
Java_dev_sodioid_Gpu_nativeSetSurface(JNIEnv *env, jclass cls, jobject surface)
{
	pthread_mutex_lock(&win_lock);
	if (window)
		ANativeWindow_release(window);
	window = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
	pthread_mutex_unlock(&win_lock);
}

JNIEXPORT jlong JNICALL
Java_dev_sodioid_Gpu_nativeFrames(JNIEnv *env, jclass cls)
{
	return (jlong)frames;
}

static void input_log(const char *msg)
{
	sink_log(NULL, msg);
}

/* Listen for the touchscreen and side keys. Returns 0 or -errno. */
JNIEXPORT jint JNICALL
Java_dev_sodioid_Gpu_nativeStartInput(JNIEnv *env, jclass cls, jstring touch, jstring keys)
{
	const char *t = (*env)->GetStringUTFChars(env, touch, NULL);
	const char *k = (*env)->GetStringUTFChars(env, keys, NULL);
	int r = input_start(INPUT_TOUCH, t, input_log);

	if (!r)
		r = input_start(INPUT_KEYS, k, input_log);
	(*env)->ReleaseStringUTFChars(env, touch, t);
	(*env)->ReleaseStringUTFChars(env, keys, k);
	return r;
}

JNIEXPORT void JNICALL
Java_dev_sodioid_Gpu_nativeTouch(JNIEnv *env, jclass cls, jint slot, jint x, jint y, jint action)
{
	input_touch(slot, x, y, action);
}

JNIEXPORT void JNICALL
Java_dev_sodioid_Gpu_nativeKey(JNIEnv *env, jclass cls, jint code, jboolean pressed)
{
	input_key(code, pressed);
}

/* The channel to the guest's services. Returns 0 or -errno. */
JNIEXPORT jint JNICALL
Java_dev_sodioid_Gpu_nativeStartVsock(JNIEnv *env, jclass cls, jstring path)
{
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	int r = vsock_start(p, input_log);

	(*env)->ReleaseStringUTFChars(env, path, p);
	return r;
}

/* The guest's network card. Returns 0 or -errno. */
JNIEXPORT jint JNICALL
Java_dev_sodioid_Gpu_nativeStartNet(JNIEnv *env, jclass cls, jstring path)
{
	const char *p = (*env)->GetStringUTFChars(env, path, NULL);
	int r = net_start(p, input_log);

	(*env)->ReleaseStringUTFChars(env, path, p);
	return r;
}

JNIEXPORT jint JNICALL
Java_dev_sodioid_Gpu_nativeVsockConnect(JNIEnv *env, jclass cls, jint port)
{
	return vsock_connect(port);
}
