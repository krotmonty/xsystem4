#ifdef __ANDROID__

#include <jni.h>
#include <stdbool.h>

#include "gfx/gfx.h"
#include "input.h"
#include "spatial_ipc.h"

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSetSkipToggle(
	JNIEnv *env, jclass clazz, jboolean enabled)
{
	(void)env;
	(void)clazz;
	input_set_android_skip_toggle(enabled == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSendMouseWheel(
	JNIEnv *env, jclass clazz, jint delta)
{
	(void)env;
	(void)clazz;
	input_send_android_wheel((int)delta);
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSendRightClick(
	JNIEnv *env, jclass clazz, jboolean pressed)
{
	(void)env;
	(void)clazz;
	input_send_android_right_click(pressed == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSendLogicalClick(
	JNIEnv *env, jclass clazz, jint lx, jint ly, jboolean pressed)
{
	(void)env;
	(void)clazz;
	input_send_android_logical_click((int)lx, (int)ly, pressed == JNI_TRUE);
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSetSurfaceOrigin(
	JNIEnv *env, jclass clazz, jint sx, jint sy)
{
	(void)env;
	(void)clazz;
	spatial_ipc_set_surface_origin((int)sx, (int)sy);
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSetPortraitTopAlign(
	JNIEnv *env, jclass clazz, jboolean enabled, jint top_inset_px)
{
	(void)env;
	(void)clazz;
	gfx_set_portrait_top_align(enabled == JNI_TRUE, (int)top_inset_px);
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeResetInputState(
	JNIEnv *env, jclass clazz)
{
	(void)env;
	(void)clazz;
	input_reset_android_state();
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSpatialClear(
	JNIEnv *env, jclass clazz)
{
	(void)env;
	(void)clazz;
	spatial_ipc_clear();
}

JNIEXPORT void JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeSpatialShutdown(
	JNIEnv *env, jclass clazz)
{
	(void)env;
	(void)clazz;
	spatial_ipc_shutdown();
}

JNIEXPORT jboolean JNICALL
Java_io_github_kichikuou_xsystem4_XSystem4Native_nativeGetViewport(
	JNIEnv *env, jclass clazz, jintArray out_array)
{
	(void)clazz;
	if (!out_array || (*env)->GetArrayLength(env, out_array) < 6)
		return JNI_FALSE;

	int vals[6] = { 0, 0, 0, 0, 0, 0 };
	if (!gfx_get_viewport_metrics(&vals[0], &vals[1], &vals[2], &vals[3], &vals[4], &vals[5]))
		return JNI_FALSE;

	jint jvals[6];
	for (int i = 0; i < 6; i++)
		jvals[i] = (jint)vals[i];
	(*env)->SetIntArrayRegion(env, out_array, 0, 6, jvals);
	return JNI_TRUE;
}

#endif /* __ANDROID__ */
