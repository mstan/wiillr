/* SPDX-License-Identifier: GPL-3.0-or-later
 *
 * One thread for the remix core, so that the game goes on while it works.
 * Started with the first picture of an enabled package, joined with it. */
#include "remix_worker.h"
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <thread>
#ifdef __APPLE__
#include <pthread.h>
#endif

namespace {
struct Worker {
    std::mutex mutex;
    std::condition_variable changed;
    void (*job)(void){};
    bool stopping{};
    std::thread thread;

    void run() {
#ifdef __APPLE__
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE,0);
#endif
        std::unique_lock lock(mutex);
        for(;;) {
            changed.wait(lock,[this]{return job || stopping;});
            if(!job)return;
            const auto work=job;
            lock.unlock();work();lock.lock();
            job=nullptr;changed.notify_all();
        }
    }
};
Worker* worker;
}
extern "C" void wii_remix_worker_start(void (*job)(void)) {
    try {
        if(!worker) {
            auto* created=new Worker;
            try {created->thread=std::thread([created]{created->run();});}
            catch(...) {delete created;throw;}
            worker=created;
        }
    }catch(const std::exception&) {job();return;} /* No thread to be had: do it here. */
    {std::lock_guard lock(worker->mutex);worker->job=job;}
    worker->changed.notify_all();
}
extern "C" bool wii_remix_worker_done(bool wait) {
    if(!worker)return true;
    std::unique_lock lock(worker->mutex);
    if(wait)worker->changed.wait(lock,[]{return !worker->job;});
    return !worker->job;
}
extern "C" void wii_remix_worker_stop(void) {
    if(!worker)return;
    {std::lock_guard lock(worker->mutex);worker->stopping=true;}
    worker->changed.notify_all();
    worker->thread.join();
    delete worker;worker=nullptr;
}
