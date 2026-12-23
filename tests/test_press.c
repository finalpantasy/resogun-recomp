/* The button-to-display time (src/runtime_press.c): one line a press, with the right parts. */
#include "../src/runtime_press.c"
#include <assert.h>
#include <string.h>

static char line[320];
/* Pictures `gap` apart up to and including `end`. */
static void pictures(uint64_t from, uint64_t end, uint64_t gap) {
    for (uint64_t t=from;t<=end;t+=gap) assert(!runtime_press_shown(0,t,0,line,sizeof line));
}

int main(void) {
    enum { S=1000000 };
    /* Nothing pressed: no picture is anyone's. */
    runtime_press_read(0,S);
    assert(!runtime_press_submit(S));
    pictures(S,2*S,16667);

    /* A press at 3 s: read 5.5 ms later, in the second picture after that; the game reads every 16.7 ms. */
    for (int i=4;i>0;--i) runtime_press_read(0,3*S+5500-i*16700);
    pictures(2*S+16667,3*S+30000,16667);
    runtime_press_down(3*S);
    assert(!runtime_press_submit(3*S+1000)); /* the picture sent before the game saw it is not its answer */
    runtime_press_read(1,3*S+5500);
    assert(!runtime_press_submit(3*S+6800)); /* made before the read */
    const unsigned id=runtime_press_submit(3*S+17500);
    assert(id && !runtime_press_submit(3*S+18000)); /* only that one */
    runtime_press_read(1,3*S+22000);         /* still held */
    assert(!runtime_press_shown(id+1,3*S+37000,0,line,sizeof line));
    assert(runtime_press_shown(id,3*S+37750,0,line,sizeof line));
    puts(line);
    assert(strstr(line,"Press: 37.8 ms") || strstr(line,"Press: 37.7 ms"));
    assert(strstr(line,"(5.5 until") && strstr(line,"12.0 until it sent") && strstr(line,"until that was shown"));
    assert(strstr(line,"reads the buttons every 16.7 ms") && strstr(line,"; offline"));
    assert(!runtime_press_shown(id,3*S+38000,0,line,sizeof line)); /* once */

    /* Held on, then released: no new press without a new button down. */
    runtime_press_read(0,3*S+90000);
    runtime_press_read(1,3*S+95000);         /* one the port makes itself */
    assert(!runtime_press_submit(3*S+96000) && !runtime_press_submit(3*S+96500));
    runtime_press_read(0,3*S+97000);

    /* A slow second in an online room: ten pictures 100 ms apart but for one gap of 300. */
    pictures(4*S,5*S,50000);
    pictures(5*S+100000,5*S+500000,100000);
    pictures(5*S+800000,6*S+300000,100000);
    for (int i=4;i>0;--i) runtime_press_read(0,6*S+310000-i*33300);
    runtime_press_down(6*S+300000);
    runtime_press_read(1,6*S+310000);
    assert(!runtime_press_submit(6*S+326000));
    unsigned slow=runtime_press_submit(6*S+350000);
    assert(slow && slow!=id);
    /* A second press before the first one's picture does not disturb it. */
    runtime_press_read(0,6*S+360000);
    runtime_press_down(6*S+370000);
    assert(runtime_press_shown(slow,6*S+400000,2,line,sizeof line));
    puts(line);
    assert(strstr(line,"Press: 100.0 ms") && strstr(line,"every 33.3 ms") && strstr(line,"longest wait 300.0 ms") && strstr(line,"; online, 2 players"));
    assert(strstr(line," 9 pictures") || strstr(line," 8 pictures"));

    /* A press a dialog kept from the game is dropped, and the next one counts from its own start. */
    runtime_press_read(0,7*S);
    runtime_press_down(8*S);
    runtime_press_down(9*S);
    runtime_press_read(1,9*S+4000);
    assert(!runtime_press_submit(9*S+5000));
    unsigned next=runtime_press_submit(9*S+10000);
    assert(next && runtime_press_shown(next,9*S+20000,1,line,sizeof line) && strstr(line,"Press: 20.0 ms") &&
           strstr(line,"; online, 1 player") && !strstr(line,"players"));

    /* A picture that got lost does not end the measuring. */
    runtime_press_read(0,10*S);
    runtime_press_down(11*S);
    runtime_press_read(1,11*S+1000);
    assert(!runtime_press_submit(11*S+1500));
    const unsigned lost=runtime_press_submit(11*S+2000);
    assert(lost);
    runtime_press_read(0,11*S+50000);
    runtime_press_down(14*S);
    runtime_press_read(1,14*S+1000);
    assert(!runtime_press_submit(14*S+1500));
    const unsigned found=runtime_press_submit(14*S+2000);
    assert(found && found!=lost && !runtime_press_shown(lost,14*S+3000,0,line,sizeof line));
    assert(runtime_press_shown(found,14*S+9000,0,line,sizeof line) && strstr(line,"Press: 9.0 ms"));

    const uint64_t a=runtime_press_now(), b=runtime_press_now();
    assert(a && b>=a);
    puts("press: ok");
    return 0;
}
