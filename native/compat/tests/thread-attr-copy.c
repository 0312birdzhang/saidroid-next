/* Run with the product libs on LD_LIBRARY_PATH and
 * LD_PRELOAD=libsdcompat.so:libpthread_bio.so.0 to match the host lookup order. */
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint64_t words[7]; } android_attr;
static void *echo(void *arg) { return arg; }

int main(void) {
    void *compat = dlopen("libsdcompat.so", RTLD_NOW | RTLD_GLOBAL);
    void *bio = dlopen("libpthread_bio.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!compat || !bio) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    int (*init)(android_attr *) = dlsym(compat, "bionic_pthread_attr_init");
    int (*destroy)(android_attr *) = dlsym(compat, "bionic_pthread_attr_destroy");
    int (*setsize)(android_attr *, size_t) = dlsym(compat, "bionic_pthread_attr_setstacksize");
    int (*getsize)(const android_attr *, size_t *) = dlsym(bio, "bionic_pthread_attr_getstacksize");
    int (*create)(uintptr_t *, const android_attr *, void *(*)(void *), void *) =
        dlsym(compat, "bionic_pthread_create");
    int (*join)(uintptr_t, void **) = dlsym(bio, "bionic_pthread_join");
    assert(init && destroy && setsize && getsize && create && join);
    android_attr original, copy, other;
    assert(!init(&original));
    copy = original;
    assert(!destroy(&original));
    uintptr_t thread;
    void *result = NULL;
    assert(!create(&thread, &copy, echo, &copy));
    assert(!join(thread, &result) && result == &copy);
    assert(!init(&other));
    assert(!setsize(&other, 1024 * 1024));
    assert(!destroy(&copy));
    size_t size;
    assert(!getsize(&other, &size) && size == 1024 * 1024);
    assert(!destroy(&other));
    assert(!init(&original));
    copy = original;
    assert(!setsize(&copy, 512 * 1024));
    assert(!destroy(&original));
    assert(!getsize(&copy, &size) && size == 512 * 1024);
    assert(!create(&thread, &copy, echo, &original));
    assert(!join(thread, &result) && result == &original);
    assert(!destroy(&copy));
    int (*mi)(void *, const void *) = dlsym(compat, "bionic_pthread_mutex_init");
    int (*ai)(void *) = dlsym(compat, "bionic_pthread_mutexattr_init");
    int (*at)(void *, int) = dlsym(compat, "bionic_pthread_mutexattr_settype");
    int (*ad)(void *) = dlsym(compat, "bionic_pthread_mutexattr_destroy");
    int (*lock)(void *) = dlsym(bio, "bionic_pthread_mutex_trylock");
    int (*unlock)(void *) = dlsym(bio, "bionic_pthread_mutex_unlock");
    int (*md)(void *) = dlsym(bio, "bionic_pthread_mutex_destroy");
    assert(mi && ai && at && ad && lock && unlock && md);
    for (int i = 0; i < 20000; ++i) {
        uint64_t mutex[5] = {0};
        uint32_t attr[2] = {0, 0x12345678};
        assert(!ai(attr) && !at(attr, 1));
        assert(!mi(mutex, attr) && !ad(attr));
        assert(attr[1] == 0x12345678);
        assert(!lock(mutex) && !lock(mutex));
        assert(!unlock(mutex) && !unlock(mutex) && !md(mutex));
    }
    puts("thread-attr-copy OK");
}
