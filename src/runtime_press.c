/* How long Cross takes from the button to the display, one log line a press ("Press: ..."), to compare
 * online play with offline and one PC with another. A press is followed through four moments:
 *   the pad's host thread sees the button go down (runtime_pad.c),
 *   the game reads its pad with the button down,
 *   the game submits the picture that shows it (the flip's submit, video_out.cpp),
 *   that picture has gone to the display (vkQueuePresent returned, videoout/driver.cpp).
 * Everybody's Golf shows a press in the second picture it submits after the read; the first was made
 * before it. That holds in both of its modes, checked on the pictures themselves: at the shot bar it
 * reads its pad and draws 60 times a second; elsewhere it reads 30 times a second, and a second thread
 * submits a picture in between.
 * Not in it: the keyboard's own delay, and after the last moment the wait for the display's next
 * refresh and the display itself. Presses only the port makes (skip_intro) are not measured. */
#include "runtime.h"
#include <stdatomic.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>

enum { PRESS_NONE, PRESS_DOWN, PRESS_READ, PRESS_SENT };
enum { PRESS_LOST_US=2000000, PRESS_PICTURES=256 /* over a second of them at 180 Hz */, PRESS_READS=4 };
static pthread_mutex_t press_lock=PTHREAD_MUTEX_INITIALIZER;
static _Atomic int press_state; /* written under press_lock */
static struct { uint64_t down, read, sent, reads_us; unsigned id; int pictures; } press; /* under press_lock */

uint64_t runtime_press_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000u+(uint64_t)t.tv_nsec/1000u;
}

/* Pad host thread, before the sample with the button goes to the game. A press is followed to the end
 * before the next one counts, unless the game never read it or its picture got lost. */
void runtime_press_down(uint64_t us) {
    pthread_mutex_lock(&press_lock);
    const int state=atomic_load(&press_state);
    if (state==PRESS_NONE || state==PRESS_DOWN || us-press.down>PRESS_LOST_US) {
        press.down=us;
        atomic_store(&press_state,PRESS_DOWN);
    }
    pthread_mutex_unlock(&press_lock);
}

/* The game's pad read: `held` is Cross as the game gets it. */
void runtime_press_read(int held, uint64_t us) {
    static int was_held; /* reads are under the pad's lock */
    static uint64_t reads[PRESS_READS]; /* the last ones, for how far apart they are */
    static unsigned count;
    const int pressed=held && !was_held;
    const uint64_t oldest=reads[count%PRESS_READS];
    was_held=held;
    reads[count++%PRESS_READS]=us;
    if (!pressed || atomic_load(&press_state)!=PRESS_DOWN) return;
    pthread_mutex_lock(&press_lock);
    if (atomic_load(&press_state)==PRESS_DOWN) {
        /* A press the game was not given (a dialog had it) is not this one. */
        const int fresh=us-press.down<=PRESS_LOST_US;
        press.read=us;
        press.reads_us=oldest ? (us-oldest)/PRESS_READS : 0;
        press.pictures=0;
        atomic_store(&press_state,fresh ? PRESS_READ : PRESS_NONE);
    }
    pthread_mutex_unlock(&press_lock);
}

/* The game submits a picture: the id it carries to runtime_press_shown, 0 when it shows no new press. */
unsigned runtime_press_submit(uint64_t us) {
    unsigned id=0;
    if (atomic_load(&press_state)!=PRESS_READ) return 0;
    pthread_mutex_lock(&press_lock);
    if (atomic_load(&press_state)==PRESS_READ && ++press.pictures==2) {
        press.sent=us;
        if (!++press.id) ++press.id;
        id=press.id;
        atomic_store(&press_state,PRESS_SENT);
    }
    pthread_mutex_unlock(&press_lock);
    return id;
}

/* Present thread, after each of the game's pictures went to the display. Returns 1 with the line to
 * log when it is the picture of a press; `players` is runtime_golf_players. */
int runtime_press_shown(unsigned id, uint64_t us, int players, char *line, size_t size) {
    static uint64_t shown[PRESS_PICTURES];
    static size_t count;
    shown[count++%PRESS_PICTURES]=us;
    if (!id) return 0;
    uint64_t down, read, sent, reads_us;
    pthread_mutex_lock(&press_lock);
    const int mine=atomic_load(&press_state)==PRESS_SENT && press.id==id;
    down=press.down; read=press.read; sent=press.sent; reads_us=press.reads_us;
    if (mine) atomic_store(&press_state,PRESS_NONE);
    pthread_mutex_unlock(&press_lock);
    if (!mine) return 0;
    /* The pictures of the last second, and the longest time between two of them. */
    unsigned pictures=1;
    uint64_t longest=0, later=us;
    for (size_t i=2;i<=count && i<=PRESS_PICTURES;++i) {
        const uint64_t at=shown[(count-i)%PRESS_PICTURES];
        if (later-at>longest) longest=later-at;
        if (us-at>=1000000) break;
        ++pictures;
        later=at;
    }
    const int used=snprintf(line,size,"Press: %.1f ms from the button to the display (%.1f until the game read it, %.1f until it sent "
             "the picture with it, %.1f until that was shown); the game reads the buttons every %.1f ms; "
             "%u pictures in the last second, longest wait %.1f ms; ",
             (double)(us-down)/1e3,(double)(read-down)/1e3,(double)(sent-read)/1e3,(double)(us-sent)/1e3,
             (double)reads_us/1e3,pictures,(double)longest/1e3);
    if (used>0 && (size_t)used<size) {
        if (players>0) snprintf(line+used,size-(size_t)used,"online, %d player%s",players,players==1 ? "" : "s");
        else snprintf(line+used,size-(size_t)used,"offline");
    }
    return 1;
}
