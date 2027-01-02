#include <jni.h>
#include <stdint.h>

uint32_t android_updater_start(uint64_t vm_ptr, uint64_t activity_ptr);

JNIEXPORT jint JNICALL Java_MissingBridge_start(JNIEnv *env, jclass cls, jobject activity) {
    (void)cls;
    JavaVM *vm = NULL;
    if ((*env)->GetJavaVM(env, &vm) != JNI_OK) return -1;
    return (jint)android_updater_start((uint64_t)(uintptr_t)vm, (uint64_t)(uintptr_t)activity);
}
