#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <pthread.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "shmringbuffer.hh"

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,         \
                    __LINE__, #cond);                                        \
            abort();                                                         \
        }                                                                    \
    } while (0)

struct TestPod {
    uint64_t seq;
    uint64_t check;
    char label[48];

    const std::string unparse() const {
        return std::string(label);
    }
};

struct SlowUnparsePod {
    int id;
    int sleep_us;
    char text[32];

    const std::string unparse() const {
        if (sleep_us > 0)
            usleep(static_cast<useconds_t>(sleep_us));
        return std::string(text);
    }
};

struct CStrPod {
    char text[32];
    const char* unparse() const {
        return text;
    }
};

static TestPod make_pod(uint64_t seq) {
    TestPod p;
    memset(&p, 0, sizeof(p));
    p.seq = seq;
    p.check = seq ^ 0x5A5AA5A5F0F00F0FULL;
    snprintf(p.label, sizeof(p.label), "item-%llu", (unsigned long long)seq);
    return p;
}

static std::string make_shm_name(const char* tag) {
    char buf[128];
    snprintf(buf, sizeof(buf), "/shm_rb_test_%s_%d", tag, (int)getpid());
    return std::string(buf);
}

static void test_reference_parity() {
    const size_t caps[] = {2, 3, 4, 17, 20, 64, 1009};
    for (size_t c = 0; c < sizeof(caps) / sizeof(caps[0]); ++c) {
        const size_t cap = caps[c];
        std::string path = make_shm_name("parity");
        shm_unlink(path.c_str());

        ShmRingBuffer<TestPod> ring(cap, true, path.c_str());
        CHECK(ring.capacity() == cap);
        CHECK(ring.begin() == 0);
        CHECK(ring.end() == 0);
        CHECK(ring.unparse().empty());

        // Empty dump_front must leave indices unchanged
        (void)ring.dump_front();
        CHECK(ring.begin() == 0 && ring.end() == 0);

        std::deque<TestPod> ref;
        size_t rb = 0, re = 0;

        for (int step = 0; step < 3000; ++step) {
            int op = step % 11;
            if (op == 10 && step % 33 == 0) {
                ring.clear();
                ref.clear();
                rb = re = 0;
            } else if (op == 7 || op == 8) {
                if (rb != re) {
                    TestPod got = ring.dump_front();
                    TestPod exp = ref.front();
                    ref.pop_front();
                    rb = (rb + 1) % cap;
                    CHECK(memcmp(&got, &exp, sizeof(TestPod)) == 0);
                } else {
                    (void)ring.dump_front();
                }
            } else {
                TestPod p = make_pod(static_cast<uint64_t>(cap * 10000 + step));
                ring.push_back(p);
                ref.push_back(p);
                re = (re + 1) % cap;
                if (re == rb) {
                    ref.pop_front();
                    rb = (rb + 1) % cap;
                }
            }

            CHECK(ring.begin() == rb);
            CHECK(ring.end() == re);
            CHECK(ring.capacity() == cap);

            if (step % 29 == 0) {
                std::string exp_s;
                for (size_t i = 0; i < ref.size(); ++i) {
                    exp_s += ref[i].unparse();
                    exp_s.push_back('\n');
                }
                CHECK(ring.unparse() == exp_s);
            }
        }
        shm_unlink(path.c_str());
    }
}

static void test_unparse_edge_cases() {
    std::string path = make_shm_name("unparse");

    // Single element at wrapped boundary (begin = cap - 1, end = 0)
    shm_unlink(path.c_str());
    {
        const size_t cap = 5;
        ShmRingBuffer<TestPod> ring(cap, true, path.c_str());
        for (size_t i = 0; i < cap - 1; ++i) {
            ring.push_back(make_pod(i));
            (void)ring.dump_front();
        }
        TestPod solo = make_pod(999);
        ring.push_back(solo);
        CHECK(ring.begin() == cap - 1 && ring.end() == 0);
        CHECK(ring.unparse() == solo.unparse() + "\n");
    }
    shm_unlink(path.c_str());

    // Variable lengths and const char* unparse()
    {
        ShmRingBuffer<CStrPod> ring(8, true, path.c_str());
        std::string exp;
        for (int i = 0; i < 12; ++i) {
            CStrPod p;
            memset(&p, 0, sizeof(p));
            if (i % 2 == 0)
                snprintf(p.text, sizeof(p.text), "s%d", i);
            else
                snprintf(p.text, sizeof(p.text), "longer-entry-%04d", i);
            ring.push_back(p);
        }
        for (int i = 5; i < 12; ++i) {
            char tmp[32];
            if (i % 2 == 0)
                snprintf(tmp, sizeof(tmp), "s%d", i);
            else
                snprintf(tmp, sizeof(tmp), "longer-entry-%04d", i);
            exp += tmp;
            exp.push_back('\n');
        }
        CHECK(ring.unparse() == exp);
    }
    shm_unlink(path.c_str());
}

struct ContendArg {
    ShmRingBuffer<SlowUnparsePod>* ring;
    int id;
    int iters;
    int errors;
};

static void* slow_reader_fn(void* p) {
    ContendArg* a = static_cast<ContendArg*>(p);
    for (int i = 0; i < a->iters; ++i) {
        std::string s = a->ring->unparse();
        if (s.empty())
            a->errors++;
    }
    return NULL;
}

static void* writer_fn(void* p) {
    ContendArg* a = static_cast<ContendArg*>(p);
    for (int i = 0; i < a->iters; ++i) {
        SlowUnparsePod node;
        memset(&node, 0, sizeof(node));
        node.id = a->id * 1000 + i;
        node.sleep_us = 20;
        snprintf(node.text, sizeof(node.text), "w%d-%d", a->id, i);
        a->ring->push_back(node);
        if ((i & 7) == 0)
            (void)a->ring->dump_front();
    }
    return NULL;
}

static void* short_reader_fn(void* p) {
    ContendArg* a = static_cast<ContendArg*>(p);
    size_t cap = a->ring->capacity();
    for (int i = 0; i < a->iters; ++i) {
        size_t b = a->ring->begin();
        size_t e = a->ring->end();
        size_t c = a->ring->capacity();
        if (b >= cap || e >= cap || c != cap)
            a->errors++;
    }
    return NULL;
}

static void test_rwlock_contention_and_multiprocess() {
    std::string path = make_shm_name("contend");
    shm_unlink(path.c_str());

    // Multi-thread contention: 2 long unparse() readers + 2 writers + 2 short_read_lock getters
    {
        ShmRingBuffer<SlowUnparsePod> ring(16, true, path.c_str());
        for (int i = 0; i < 8; ++i) {
            SlowUnparsePod node;
            memset(&node, 0, sizeof(node));
            node.id = i;
            node.sleep_us = 20;
            snprintf(node.text, sizeof(node.text), "init-%d", i);
            ring.push_back(node);
        }

        pthread_t th[6];
        ContendArg args[6];
        args[0] = {&ring, 0, 20, 0};
        args[1] = {&ring, 1, 20, 0};
        args[2] = {&ring, 2, 100, 0};
        args[3] = {&ring, 3, 100, 0};
        args[4] = {&ring, 4, 2000, 0};
        args[5] = {&ring, 5, 2000, 0};

        pthread_create(&th[0], NULL, slow_reader_fn, &args[0]);
        pthread_create(&th[1], NULL, slow_reader_fn, &args[1]);
        pthread_create(&th[2], NULL, writer_fn, &args[2]);
        pthread_create(&th[3], NULL, writer_fn, &args[3]);
        pthread_create(&th[4], NULL, short_reader_fn, &args[4]);
        pthread_create(&th[5], NULL, short_reader_fn, &args[5]);

        for (int i = 0; i < 6; ++i)
            pthread_join(th[i], NULL);
        for (int i = 0; i < 6; ++i)
            CHECK(args[i].errors == 0);
        CHECK(ring.begin() < 16 && ring.end() < 16);
    }
    shm_unlink(path.c_str());

    // Multi-process POSIX shared-memory fork() test
    {
        ShmRingBuffer<TestPod> master(32, true, path.c_str());
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            ShmRingBuffer<TestPod> child(32, false, path.c_str());
            for (int i = 0; i < 5000; ++i) {
                child.push_back(make_pod(static_cast<uint64_t>(200000 + i)));
                CHECK(child.end() < 32);
            }
            _exit(0);
        } else {
            for (int i = 0; i < 5000; ++i) {
                master.push_back(make_pod(static_cast<uint64_t>(100000 + i)));
                if ((i & 15) == 0)
                    (void)master.dump_front();
                CHECK(master.begin() < 32);
            }
            int status = 0;
            waitpid(pid, &status, 0);
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
            while (master.begin() != master.end()) {
                TestPod p = master.dump_front();
                CHECK(p.check == (p.seq ^ 0x5A5AA5A5F0F00F0FULL));
            }
        }
    }
    shm_unlink(path.c_str());
}

int main() {
    test_reference_parity();
    test_unparse_edge_cases();
    test_rwlock_contention_and_multiprocess();
    printf("test_ring_ops: ALL PASS\n");
    return 0;
}
