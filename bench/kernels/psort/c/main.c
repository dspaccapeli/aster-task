// Same algorithm with pthreads, at most one extra thread per CPU, as Aster's task.join does.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static atomic_int threads;
static int cpus;

static void insertion(int64_t* s, size_t n) {
    for (size_t i = 1; i < n; i++) {
        int64_t v = s[i];
        size_t j = i;
        while (j > 0 && s[j - 1] > v) { s[j] = s[j - 1]; j--; }
        s[j] = v;
    }
}

static size_t partition(int64_t* s, size_t n) {
    int64_t pivot = s[n - 1];
    size_t k = 0;
    for (size_t i = 0; i < n - 1; i++) {
        if (s[i] < pivot) { int64_t t = s[i]; s[i] = s[k]; s[k] = t; k++; }
    }
    s[n - 1] = s[k];
    s[k] = pivot;
    return k;
}

typedef struct { int64_t* s; size_t n; } job;
static void par_sort(int64_t* s, size_t n);
static void* entry(void* p) { job* j = p; par_sort(j->s, j->n); return NULL; }

static void par_sort(int64_t* s, size_t n) {
    if (n <= 32) { insertion(s, n); return; }
    size_t mid = partition(s, n);
    int64_t* hi = s + mid + 1;
    size_t hn = n - mid - 1;
    if (mid + hn > 4096 && atomic_fetch_add(&threads, 1) < cpus) {
        pthread_t t;
        job j = { hi, hn };
        pthread_create(&t, NULL, entry, &j);
        par_sort(s, mid);
        pthread_join(t, NULL);
        atomic_fetch_sub(&threads, 1);
    } else {
        if (mid + hn > 4096) atomic_fetch_sub(&threads, 1);
        par_sort(s, mid);
        par_sort(hi, hn);
    }
}

int main(void) {
    cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    size_t n = 5000000;
    int64_t* v = malloc(n * sizeof(int64_t));
    int64_t x = 12345;
    for (size_t i = 0; i < n; i++) { x = (x * 1103515245 + 12345) % 2147483648LL; v[i] = x; }
    par_sort(v, n);
    int64_t check = 0;
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && v[i - 1] > v[i]) { puts("unsorted"); return 1; }
        check = (check * 31 + v[i]) % 1000000007;
    }
    printf("%lld\n", (long long)check);
    free(v);
    return 0;
}
