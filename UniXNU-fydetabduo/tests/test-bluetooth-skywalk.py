"""Run the board's actual UART.SK queues with host-side channel and packet mocks."""
from pathlib import Path
import subprocess
import tempfile
import unittest

BT = Path(__file__).resolve().parents[1] / "package/FydetabBluetooth"


class UartSkywalk(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (BT / "UartSkywalk.c").read_text()
        queue = source[source.index("#define BT_SK_FIFO"):source.index("static void bt_sk_destroy(")]
        close = source[source.index("static errno_t bt_sk_disconnect("):source.index("static errno_t bt_sk_send(")]
        startup = source[source.index("static uint64_t bt_sk_after("):source.index("static int bt_sk_boot_sysctl ")]
        done = source[source.index("void fydetab_sk_result("):]
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.binary = Path(tmp.name) / "skywalk"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", BT, "-x", "c", "-", "-o", cls.binary],
                       input=MOCK + queue + close + PRELAUNCH + startup + done + CASES, text=True, check=True)

    def run_case(self, name):
        subprocess.run([self.binary, name], check=True, timeout=10)

    def test_tx_slot_backpressure(self):
        self.run_case("tx")

    def test_rx_short_write_and_wrap(self):
        self.run_case("rx")

    def test_rx_packet_rollback(self):
        self.run_case("rollback")

    def test_disconnect_and_late_callbacks(self):
        self.run_case("disconnect")

    def test_prelaunch_ready_error_and_timeout(self):
        self.run_case("boot")

    def test_prelaunch_progress_and_stalls(self):
        self.run_case("progress")


PRELAUNCH = r"""
// Deliberately non-nanosecond ticks and a nonzero boot origin.
#define NSEC_PER_SEC 1000000000ull
#define MS 24000ull
static uint64_t now = 30000 * MS;
static uint64_t mach_absolute_time(void) { return now; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out=ns/1000000*MS; }
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *out) { *out=ticks/MS*1000000; }
// Each entry represents a worker event. Progress alone does not signal.
enum { PROGRESS = -1, SPURIOUS = -2 };
struct event { unsigned ms; int result; };
static struct event events[12];
static unsigned sleeps, cursor;
static unsigned completions;
static uint64_t origin;
static void start_worker(void) {
    memset(events,0,sizeof(events));
    sleeps=cursor=completions=0;
    origin=now;
    fydetab_sk_begin();
}
static int msleep1(void *event, int *lock, int flags, const char *label, uint64_t deadline) {
    assert(locked && lock == &bt_sk_lock && event == &bt_sk.boot);
    assert(flags == PZERO && !strcmp(label, "btinit"));
    assert(deadline>now && deadline<=origin+24000*MS && ++sleeps<12);
    lck_mtx_unlock(lock);
    while (cursor<12 && events[cursor].ms && origin+events[cursor].ms*MS<=deadline) {
        struct event e=events[cursor++];
        now=origin+e.ms*MS;
        if (e.result==PROGRESS) {
            fydetab_sk_progress();
            continue;
        }
        if (e.result!=SPURIOUS) fydetab_sk_result(e.result,NULL);
        lck_mtx_lock(lock);
        return 0;
    }
    now=deadline;
    lck_mtx_lock(lock);
    return EWOULDBLOCK;
}
static void done_wakeup(void *event) {
    assert(!locked && event==&bt_sk.boot && bt_sk.boot>=0);
    ++completions;
}
#define wakeup done_wakeup
#define strlcpy(dst,src,size) ((void)(dst),(void)(src),(void)(size))
"""

MOCK = r"""
#include "UartSkywalk.h"
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
#define LCK_GRP_DECLARE(name,desc) int name __unused
#define LCK_MTX_DECLARE(name,group) int name
static void mock_log(const char *fmt, ...) { (void)fmt; }
#define printf mock_log
#define PZERO 0
#define msleep(...) abort()
#define uuid_copy(dst,src) memcpy(dst,src,sizeof(uuid_t))
#define uuid_clear(dst) memset(dst,0,sizeof(uuid_t))
typedef int errno_t, boolean_t, nexus_port_t;
typedef void *kern_ctl_ref, *kern_nexus_t, *kern_nexus_provider_t, *kern_channel_t;
typedef void *nexus_controller_t, *proc_t;
typedef uint8_t uuid_t[16];
static int locked, wakes;
static void lck_mtx_lock(int *l) { assert(!locked && !*l); locked=*l=1; }
static void lck_mtx_unlock(int *l) { assert(locked && *l); locked=*l=0; }
static void wakeup(void *event) { assert(locked && event); ++wakes; }

enum failure { NONE, ALLOC, LIMIT, FINALIZE, ATTACH };
static struct pool { enum failure fail; unsigned live; } pool, foreign;
static kern_nexus_t active_nexus;
typedef struct pool *kern_pbufpool_t;
struct packet {
    uint32_t offset, length, limit;
    uint8_t bytes[1032];
};
typedef struct packet *kern_packet_t, *kern_buflet_t;
typedef kern_packet_t *kern_channel_slot_t;
struct ring {
    unsigned done, count, notices, reclaims;
    kern_packet_t slots[16];
};
typedef struct ring *kern_channel_ring_t;
static int kern_channel_notify(kern_channel_ring_t r, int flags) {
    assert(!locked && !flags && fydetab_sk_session());
    ++r->notices;
    return 0;
}
static kern_channel_slot_t kern_channel_get_next_slot(kern_channel_ring_t r,
                                                      kern_channel_slot_t prev, void *ctx) {
    assert(locked && !ctx && r->count <= 16);
    kern_channel_slot_t slot = prev ? prev+1 : r->slots+r->done;
    return slot < r->slots+r->count ? slot : NULL;
}
static void kern_channel_advance_slot(kern_channel_ring_t r, kern_channel_slot_t slot) {
    assert(locked && slot >= r->slots+r->done && slot < r->slots+r->count);
    r->done = (unsigned)(slot-r->slots)+1;
}
static int kern_channel_reclaim(kern_channel_ring_t r) { assert(locked); ++r->reclaims; return 0; }
#define kern_channel_slot_get_packet(r,s) (*(s))
#define kern_packet_get_next_buflet(p,prev) (p)
#define kern_packet_get_data_length(p) ((p)->length)
#define kern_buflet_get_data_address(b) ((void *)(b)->bytes)
#define kern_buflet_get_data_offset(b) ((b)->offset)
#define kern_buflet_get_data_limit(b) ((b)->limit)
#define kern_buflet_set_data_offset(b,n) ((b)->offset=(n),0)
#define kern_buflet_set_data_length(b,n) ((b)->length=(n),0)
#define kern_packet_clear_flow_uuid(p) ((void)(p))
static int kern_nexus_get_pbufpool(kern_nexus_t nx, void *tx, kern_pbufpool_t *out) {
    assert(nx && !tx);
    *out=nx==active_nexus ? &pool : &foreign;
    return 0;
}
static int kern_pbufpool_alloc_nosleep(kern_pbufpool_t p, int count, kern_packet_t *out) {
    assert(locked && count==1);
    if (p->fail==ALLOC) return ENOMEM;
    *out=calloc(1,sizeof(**out));
    assert(*out);
    ++p->live;
    (*out)->limit=p->fail==LIMIT ? 8 : 1024;
    return 0;
}
static void kern_pbufpool_free(kern_pbufpool_t p, kern_packet_t ph) {
    assert(p->live && ph); --p->live; free(ph);
}
static int kern_packet_finalize(kern_packet_t ph) {
    assert(!ph->offset && ph->length && ph->length<=ph->limit);
    return pool.fail==FINALIZE ? EINVAL : 0;
}
static int kern_channel_slot_attach_packet(kern_channel_ring_t r, kern_channel_slot_t s,
                                            kern_packet_t ph) {
    assert(locked && r && !*s);
    if (pool.fail==ATTACH) return EBUSY;
    *s=ph; return 0;
}
#define bt_sk_destroy(ncd,provider,instance,pool) ((void)(pool))
"""

CASES = r"""
struct link { struct ring tx,rx; int channel; };
static struct link first, next;
static uint8_t bytes[BT_SK_FIFO+4096], out[sizeof(bytes)];
static uint32_t start(struct link *link, unsigned unit) {
    assert(!bt_sk.connected);
    bt_sk.connected=true;
    bt_sk.unit=unit;
    bt_sk.boot=0;
    active_nexus=bt_sk.ncd=link;
    bt_sk.pool=&pool;
    bt_sk.spec[0]=1024;
    bt_sk_termios_default();
    if (link==&next) {
        assert(bt_sk_pre_connect(NULL,NULL,&first,0,&first.channel,NULL)!=0);
        /* XNU may unwind a connection after only one ring initialized. */
        assert(!bt_sk_pre_connect(NULL,NULL,link,0,&link->channel,NULL));
        assert(!bt_sk_ring_init(NULL,link,&link->channel,&link->rx,false,NULL));
        assert(bt_sk_connected(NULL,link,&link->channel)!=0);
        bt_sk_ring_fini(NULL,link,&link->rx);
        bt_sk_disconnected(NULL,link,&link->channel);
        assert(!bt_sk.rxring && !fydetab_sk_session());
    }
    assert(!bt_sk_pre_connect(NULL,NULL,link,0,&link->channel,NULL));
    int second;
    assert(bt_sk_pre_connect(NULL,NULL,link,0,&second,NULL)!=0);
    if (link==&next) {
        assert(bt_sk_ring_init(NULL,&first,&first.channel,&first.rx,false,NULL)!=0);
        assert(bt_sk_ring_init(NULL,link,&second,&first.tx,true,NULL)!=0);
        assert(!bt_sk.rxring && !bt_sk.txring);
    }
    assert(!bt_sk_ring_init(NULL,link,&link->channel,&link->rx,false,NULL));
    assert(!fydetab_sk_session());
    assert(!bt_sk_ring_init(NULL,link,&link->channel,&link->tx,true,NULL));
    /* nxprov_advise_connect initializes both rings before nxpi_connected.
     * A delayed worker must not send old bytes to that half-open channel. */
    if (link==&next) {
        assert(bt_sk_ring_init(NULL,link,&link->channel,&first.rx,false,NULL)!=0);
        assert(bt_sk_connected(NULL,link,&second)!=0);
        assert(bt_sk.rxring==&link->rx && bt_sk.txring==&link->tx);
        assert(!fydetab_sk_session());
        assert(fydetab_sk_rx(1,bytes,1)==1);
        assert(!bt_sk.rx_len && !link->rx.notices);
    }
    assert(!bt_sk_connected(NULL,link,&link->channel));
    assert(bt_sk_pre_connect(NULL,NULL,link,0,&second,NULL)!=0);
    assert(fydetab_sk_session());
    return fydetab_sk_session();
}
static void consume(struct ring *rx, unsigned index, unsigned at, unsigned count) {
    kern_packet_t packet=rx->slots[index];
    assert(index<rx->done && packet && packet->length==count);
    assert(!memcmp(packet->bytes,bytes+at,count));
    kern_pbufpool_free(&pool,packet);
    rx->slots[index]=NULL;
}
static void test_tx(uint32_t session) {
    struct ring *tx=&first.tx;
    struct packet packets[10]={0};
    tx->count=10;
    for (unsigned i=0;i<10;++i) {
        struct packet *p=tx->slots[i]=&packets[i];
        p->offset=8;
        p->limit=sizeof(p->bytes);
        p->length=1001;
        memcpy(p->bytes+p->offset,bytes+i*1001,p->length);
    }
    /* Two unconsumed slots. A partial drain still cannot fit the next slot. */
    assert(!bt_sk_sync_tx(NULL,&first,tx,0));
    assert(tx->done==8 && bt_sk.tx_len==8008 && tx->reclaims==1);
    assert(fydetab_sk_tx(session,out,500)==500);
    assert(!bt_sk_sync_tx(NULL,&first,tx,0) && tx->done==8 && tx->reclaims==1);
    assert(fydetab_sk_tx(session,out+500,500)==500);
    assert(!bt_sk_sync_tx(NULL,&first,tx,0) && tx->done==9 && tx->reclaims==2);
    assert(fydetab_sk_tx(session,out+1000,9000)==8009);
    assert(!memcmp(out,bytes,9009) && !bt_sk.tx_len && tx->notices==3);
    /* Invalid metadata must not consume the slot or leak any prefix. */
    packets[9].offset=32;
    assert(bt_sk_sync_tx(NULL,&first,tx,0)==EPROTO && tx->done==9 && !bt_sk.tx_len);
    packets[9].offset=0;
    packets[9].length=1025;
    assert(bt_sk_sync_tx(NULL,&first,tx,0)==EPROTO && tx->done==9);
    packets[9].offset=8;
    packets[9].length=1001;
    assert(!bt_sk_sync_tx(NULL,&first,tx,0) && tx->done==10);
    assert(fydetab_sk_tx(session,out,1024)==1001 && !memcmp(out,bytes+9009,1001));
    assert(!fydetab_sk_tx(session,out,1) && tx->notices==4 && wakes==4);
}
static void test_rx(uint32_t session) {
    struct ring *rx=&first.rx;
    rx->count=1;
    assert(fydetab_sk_rx(session,bytes,713)==713);
    assert(!bt_sk_sync_rx(NULL,&first,rx,0));
    consume(rx,0,0,713);
    /* Non-aligned FIFO head forces both memcpy halves on the next pass. */
    assert(fydetab_sk_rx(session,bytes,BT_SK_FIFO+1500)==BT_SK_FIFO);
    assert(!fydetab_sk_rx(session,bytes+BT_SK_FIFO,1500) && rx->notices==2);
    assert(!bt_sk_sync_rx(NULL,&first,rx,0) && bt_sk.rx_len==BT_SK_FIFO);
    rx->count=3;
    assert(!bt_sk_sync_rx(NULL,&first,rx,0) && bt_sk.rx_len==BT_SK_FIFO-2048);
    assert(fydetab_sk_rx(session,bytes+BT_SK_FIFO,1500)==1500);
    rx->count=16;
    assert(!bt_sk_sync_rx(NULL,&first,rx,0) && !bt_sk.rx_len && rx->done==11);
    for (unsigned i=0;i<9;++i) consume(rx,i+1,i*1024,1024);
    consume(rx,10,9216,476);
    assert(rx->notices==3 && wakes==3 && !bt_sk.rx_dropped);
}
static void test_rollback(uint32_t session) {
    struct ring *rx=&first.rx;
    rx->count=2;
    assert(fydetab_sk_rx(session,bytes,1157)==1157);
    for (int fail=ALLOC;fail<=ATTACH;++fail) {
        pool.fail=fail;
        assert(!bt_sk_sync_rx(NULL,&first,rx,0));
        assert(!pool.live && !rx->done && !bt_sk.rx_head && bt_sk.rx_len==1157);
    }
    pool.fail=NONE;
    assert(!bt_sk_sync_rx(NULL,&first,rx,0) && !bt_sk.rx_len);
    consume(rx,0,0,1024);
    consume(rx,1,1024,133);
}
static void test_disconnect(uint32_t session) {
    struct packet tx={.length=50,.limit=1024};
    memcpy(tx.bytes,bytes,50);
    first.tx.count=1;
    first.tx.slots[0]=&tx;
    bt_sk.boot=-1;
    assert(!fydetab_sk_session() && bt_sk_sync_tx(NULL,&first,&first.tx,0)==EAGAIN);
    bt_sk.boot=0;
    assert(!bt_sk_sync_tx(NULL,&first,&first.tx,0) && bt_sk.tx_len==50);
    assert(fydetab_sk_rx(session,bytes,51)==51);
    bt_sk_pre_disconnect(NULL,&first,&first.channel);
    assert(!fydetab_sk_session() && !fydetab_sk_tx(session,out,50));
    assert(bt_sk_sync_rx(NULL,&first,&first.rx,0)==ENOTCONN);
    assert(!bt_sk_disconnect(NULL,1,NULL));
    assert(!bt_sk.rx_len && !bt_sk.tx_len && !bt_sk.rxring && !bt_sk.txring);
    assert(!memcmp(bt_sk.rx,out,BT_SK_FIFO) && !memcmp(bt_sk.tx,out,BT_SK_FIFO));
    uint32_t current=start(&next,2);
    assert(current && current!=session);
    /* Teardown of the old channel arrives after a new control connection. */
    assert(bt_sk_ring_init(NULL,&first,&first.channel,&first.tx,true,NULL)!=0);
    assert(bt_sk_ring_init(NULL,&first,&first.channel,&first.rx,false,NULL)!=0);
    bt_sk_pre_disconnect(NULL,&first,&first.channel);
    bt_sk_ring_fini(NULL,&first,&first.rx);
    bt_sk_ring_fini(NULL,&first,&first.tx);
    bt_sk_disconnected(NULL,&first,&first.channel);
    assert(!bt_sk_disconnect(NULL,1,NULL));
    assert(fydetab_sk_session()==current);
    assert(bt_sk_sync_tx(NULL,&first,&first.tx,0)==ENOTCONN);
    assert(bt_sk_sync_rx(NULL,&first,&first.rx,0)==ENOTCONN);
    assert(bt_sk_sync_tx(NULL,&next,&first.tx,0)==ENOTCONN);
    assert(bt_sk_sync_rx(NULL,&first,&next.rx,0)==ENOTCONN);
    uint64_t dropped=bt_sk.rx_dropped;
    assert(fydetab_sk_rx(session,bytes,11)==11 && !bt_sk.rx_len && bt_sk.rx_dropped==dropped+11);
    next.tx.count=1;
    next.tx.slots[0]=&tx;
    assert(!bt_sk_sync_tx(NULL,&next,&next.tx,0));
    assert(fydetab_sk_tx(session,out,50)==0 && bt_sk.tx_len==50);
    assert(fydetab_sk_tx(current,out,50)==50 && !memcmp(out,bytes,50));
    /* Resetting holds new connections and drops session to 0 until re-armed. */
    fydetab_sk_resetting();
    assert(bt_sk.boot==-1 && !fydetab_sk_session());
    assert(bt_sk_sync_tx(NULL,&next,&next.tx,0)==EAGAIN);
    fydetab_sk_result(0,NULL);
    assert(bt_sk.boot==0 && fydetab_sk_session()==current);
    assert(!bt_sk_disconnect(NULL,2,NULL) && !fydetab_sk_session());
}
int main(int argc,char **argv) {
    assert(argc==2);
    if (!strcmp(argv[1],"boot")) {
        assert(fydetab_sk_prelaunch()==ENXIO && !sleeps);
        start_worker();
        now+=3600*MS;
        assert(fydetab_sk_prelaunch()==ETIMEDOUT && sleeps==1 && !locked);
        assert(now==origin+5000*MS && bt_sk.boot==-1 && !completions);
        fydetab_sk_progress();
        assert(fydetab_sk_prelaunch()==ETIMEDOUT && sleeps==1);
        fydetab_sk_result(0,NULL);
        assert(!fydetab_sk_prelaunch() && sleeps==1 && completions==1);
        start_worker();
        events[0]=(struct event){40,EIO};
        assert(fydetab_sk_prelaunch()==EIO && sleeps==1 && !locked && completions==1);
        assert(now==origin+40*MS && fydetab_sk_prelaunch()==EIO && sleeps==1);
        start_worker();
        events[0]=(struct event){1274,0};
        assert(!fydetab_sk_prelaunch() && sleeps==1 && !locked && completions==1);
        assert(now==origin+1274*MS && !fydetab_sk_prelaunch() && sleeps==1);
        return 0;
    }
    if (!strcmp(argv[1],"progress")) {
        start_worker();
        events[0]=(struct event){123,SPURIOUS};
        events[1]=(struct event){2300,SPURIOUS};
        assert(fydetab_sk_prelaunch()==ETIMEDOUT && now==origin+5000*MS && !locked);
        start_worker();
        events[0]=(struct event){3245,PROGRESS};
        assert(fydetab_sk_prelaunch()==ETIMEDOUT && now==origin+8245*MS && !locked);
        start_worker();
        for (unsigned i=0;i<5;++i) events[i]=(struct event){4000*(i+1),PROGRESS};
        events[5]=(struct event){21913,0};
        assert(!fydetab_sk_prelaunch() && now==origin+21913*MS && !locked);
        start_worker();
        now+=3000*MS;
        fydetab_sk_progress();
        for (unsigned i=0;i<5;++i) events[i]=(struct event){7000+4000*i,PROGRESS};
        assert(fydetab_sk_prelaunch()==ETIMEDOUT && now==origin+24000*MS && !locked);
        assert(bt_sk.boot==-1 && cursor==5);
        start_worker();
        now+=25000*MS;
        assert(fydetab_sk_prelaunch()==ETIMEDOUT && !sleeps && !locked);
        return 0;
    }
    for (unsigned i=0;i<sizeof(bytes);++i) bytes[i]=(uint8_t)(i*17+i/251+3);
    bt_sk.session=UINT32_MAX;
    const uint32_t session=start(&first,1);
    assert(session==1);
    if (!strcmp(argv[1],"tx")) test_tx(session);
    else if (!strcmp(argv[1],"rx")) test_rx(session);
    else if (!strcmp(argv[1],"rollback")) test_rollback(session);
    else if (!strcmp(argv[1],"disconnect")) test_disconnect(session);
    else abort();
    assert(!locked && !pool.live && !bt_sk.busy);
}
"""

if __name__ == "__main__":
    unittest.main()
