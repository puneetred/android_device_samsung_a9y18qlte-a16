#include <dlfcn.h>
#include <stddef.h>

__attribute__((visibility("default")))
void *sk_dup(const void *sk) {
    static void *(*real_sk_dup)(const void *) = NULL;
    if (!real_sk_dup) {
        real_sk_dup = (void *(*)(const void *))dlsym(RTLD_DEFAULT, "OPENSSL_sk_dup");
    }
    return real_sk_dup ? real_sk_dup(sk) : NULL;
}
