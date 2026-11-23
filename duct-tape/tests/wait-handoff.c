#include <darlingserver/duct-tape/hooks.internal.h>
#include <darlingserver/duct-tape/thread.h>
#include <darlingserver/duct-tape/log.h>
#include <kern/thread.h>
#include <kern/timer_call.h>

extern int puts(const char *);
extern int fflush(void *);
extern void abort(void) __attribute__((noreturn));
#undef assert
#define assert(x) do { if (!(x)) { puts("FAILED: " #x); fflush(NULL); abort(); } } while (0)

// Exercise the real thread wait and mutex code. The hooks force a signal at
// the suspension boundary, where the old implementation discarded the wakeup.
struct Recipient {
    dtape_thread_t thread;
    bool suspended;
    unsigned wakes;
    unsigned lost;
};
static struct Recipient waiting, signalling;
static dtape_thread_t *current;

static dtape_thread_t *current_hook(void) { return current; }

static void resume_hook(void *context) {
    struct Recipient *r = context;

    if (r->suspended)
        r->wakes++;
    else
        r->lost++;
}

static void wake_waiter(wait_result_t result) {
    current = &signalling.thread;
    thread_lock(&waiting.thread.xnu_thread);
    assert(thread_go(&waiting.thread.xnu_thread, result, WQ_OPTION_NONE) == KERN_SUCCESS);
    thread_unlock(&waiting.thread.xnu_thread);
    current = &waiting.thread;
}

static void signal_waiter(void) {
    wake_waiter(THREAD_AWAKENED);
}

static void suspend_hook(void *context, void (*continuation)(void *), void *parameter, libsimple_lock_t *unlock) {
    assert(context == &waiting);
    assert(continuation == NULL);
    assert(parameter == &waiting.thread);

    if (unlock) {
        assert(!libsimple_lock_try_lock(unlock));
        waiting.suspended = true;
        libsimple_lock_unlock(unlock);
        signal_waiter();
    } else {
        // Force the signal into the old check-to-suspend gap.
        signal_waiter();
        waiting.suspended = true;
    }
    assert(waiting.lost == 0 && waiting.wakes == 1);
}

static const dtape_hooks_t hooks = {
    .current_thread = current_hook,
    .thread_suspend = suspend_hook,
    .thread_resume = resume_hook,
};
const dtape_hooks_t *dtape_hooks = &hooks;

void dtape_log(dtape_log_level_t level, const char *format, ...) { (void)level; (void)format; }
void (panic)(const char *format, ...) { (void)format; abort(); }
boolean_t timer_call_cancel(timer_call_t call) { (void)call; abort(); }

int main(void) {
    current = &waiting.thread;
    waiting.thread.context = &waiting;
    signalling.thread.context = &signalling;
    thread_lock_init(&waiting.thread.xnu_thread);
    thread_lock_init(&signalling.thread.xnu_thread);

    // A wake before thread_block_parameter must clear the wait state itself.
    // resume() has nothing to resume yet, so this later block must not suspend.
    const wait_result_t results[] = {THREAD_AWAKENED, THREAD_TIMED_OUT, THREAD_INTERRUPTED};
    for (unsigned i = 0; i < sizeof(results) / sizeof(results[0]); ++i) {
        waiting.suspended = false;
        waiting.wakes = waiting.lost = 0;
        waiting.thread.xnu_thread.state = TH_WAIT | TH_UNINT;
        waiting.thread.xnu_thread.wait_result = THREAD_WAITING;
        wake_waiter(results[i]);
        assert((waiting.thread.xnu_thread.state & (TH_WAIT | TH_UNINT)) == 0);
        assert(thread_block_parameter(NULL, NULL) == results[i]);
        assert(!waiting.suspended && waiting.wakes == 0 && waiting.lost == 1);
    }

    for (unsigned i = 0; i < 1000; ++i) {
        waiting.suspended = false;
        waiting.wakes = waiting.lost = 0;
        waiting.thread.xnu_thread.state = TH_WAIT;
        waiting.thread.xnu_thread.wait_result = THREAD_WAITING;
        assert(thread_block_parameter(NULL, NULL) == THREAD_AWAKENED);
        assert(waiting.wakes == 1 && waiting.lost == 0);
    }

    waiting.thread.xnu_thread.state = 0;
    waiting.thread.xnu_thread.wait_result = THREAD_AWAKENED;
    assert(thread_block_parameter(NULL, NULL) == THREAD_AWAKENED);
    puts("HANDOFF PASS early wake, 1000 boundary wakeups, already-awakened wait");
}
