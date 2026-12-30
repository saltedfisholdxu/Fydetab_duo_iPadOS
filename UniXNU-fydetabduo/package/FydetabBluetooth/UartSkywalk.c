/* SPDX-License-Identifier: APSL-2.0 */
/* Copyright (c) 2026 daimile2 and contributors.
 * Adapted from UniXNU/QcaBluetooth for Fydetab Duo 21H461, 2026-12-29.
 * See UartSkywalk.c.license. The UART worker exclusively owns the UART and
 * power, and exchanges only H4 bytes with the system Bluetooth service.
 */
#include "UartSkywalk.h"
#include <kern/clock.h>
#include <kern/locks.h>
#include <skywalk/os_skywalk.h>
#include <sys/kern_control.h>
#include <sys/mbuf.h>
#include <sys/mcache.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <uuid/uuid.h>
#define BT_SK_FIFO 8192u

static uint32_t bt_sk_speed = 115200;
struct bt_termios64 {
  uint64_t iflag, oflag, cflag, lflag;
  uint8_t cc[20];
  uint32_t pad;
  uint64_t ispeed, ospeed;
};
static LCK_GRP_DECLARE(bt_sk_grp, "unixnu.bt.uart.sk");
static LCK_MTX_DECLARE(bt_sk_lock, &bt_sk_grp);
static struct {
  kern_ctl_ref ctl;
  bool connected, creating, closing;
  kern_nexus_t pending, nexus;
  kern_channel_t channel;
  uint32_t unit, spec[3];
  struct bt_termios64 termios;
  nexus_controller_t ncd;
  uuid_t provider, instance;
  kern_pbufpool_t pool;
  kern_channel_ring_t rxring, txring;
  unsigned busy;
  uint32_t rx_head, rx_len, tx_head, tx_len;
  uint8_t rx[BT_SK_FIFO], tx[BT_SK_FIFO];
  int boot; /* -1 pending, 0 ready, else errno */
  uint64_t started, idle_deadline, hard_deadline;
  uint32_t session;
  pid_t owner;
  char firmware[64];
  uint64_t rx_dropped;
} bt_sk = {.boot = ENXIO, .spec = {2048, 16, 16}};

static void bt_sk_termios_default(void) {
  memset(&bt_sk.termios, 0, sizeof(bt_sk.termios));
  /* The hardware line: 8N1, CREAD, RTS/CTS. */
  bt_sk.termios.cflag = 0x300 | 0x800 | 0x8000 | 0x10000 | 0x20000;
  bt_sk.termios.ispeed = bt_sk.termios.ospeed = bt_sk_speed;
}
static void bt_sk_fifo_put(uint8_t *fifo, uint32_t head, uint32_t *len, const uint8_t *data, uint32_t n) {
  uint32_t at = (head + *len) % BT_SK_FIFO, first = MIN(n, BT_SK_FIFO - at);
  memcpy(fifo + at, data, first);
  memcpy(fifo, data + first, n - first);
  *len += n;
}
static void bt_sk_fifo_get(const uint8_t *fifo, uint32_t *head, uint32_t *len, uint8_t *data, uint32_t n) {
  uint32_t first = MIN(n, BT_SK_FIFO - *head);
  memcpy(data, fifo + *head, first);
  memcpy(data + first, fifo, n - first);
  *head = (*head + n) % BT_SK_FIFO;
  *len -= n;
}
/* Ring notification outside the lock; disconnect drains these first. */
static void bt_sk_notify(kern_channel_ring_t ring) {
  if (!ring) {
    lck_mtx_unlock(&bt_sk_lock);
    return;
  }
  ++bt_sk.busy;
  lck_mtx_unlock(&bt_sk_lock);
  (void)kern_channel_notify(ring, 0);
  lck_mtx_lock(&bt_sk_lock);
  if (!--bt_sk.busy)
    wakeup(&bt_sk.busy);
  lck_mtx_unlock(&bt_sk_lock);
}
/* Called with the transport lock held by both sync callbacks. */
static errno_t bt_sk_io_status(void) {
  if (!bt_sk.connected || bt_sk.closing || !bt_sk.nexus)
    return ENOTCONN;
  return bt_sk.boot < 0 ? EAGAIN : bt_sk.boot;
}

/* UART owner side. rx_put returns the bytes taken: all of them while no
 * RX ring exists (discarded), else what fits in the FIFO. */
uint32_t fydetab_sk_rx(uint32_t session, const uint8_t *data, uint32_t n) {
  if (!n)
    return 0;
  lck_mtx_lock(&bt_sk_lock);
  if (!session || session != bt_sk.session || !bt_sk.rxring || bt_sk_io_status()) {
    bt_sk.rx_dropped += n;
    lck_mtx_unlock(&bt_sk_lock);
    return n;
  }
  if (n > BT_SK_FIFO - bt_sk.rx_len)
    n = BT_SK_FIFO - bt_sk.rx_len;
  if (!n) {
    lck_mtx_unlock(&bt_sk_lock);
    return 0;
  }
  bt_sk_fifo_put(bt_sk.rx, bt_sk.rx_head, &bt_sk.rx_len, data, n);
  bt_sk_notify(bt_sk.rxring);
  return n;
}
uint32_t fydetab_sk_tx(uint32_t session, uint8_t *data, uint32_t max) {
  lck_mtx_lock(&bt_sk_lock);
  if (!session || session != bt_sk.session || !bt_sk.txring || bt_sk_io_status()) {
    lck_mtx_unlock(&bt_sk_lock);
    return 0;
  }
  uint32_t n = bt_sk.tx_len < max ? bt_sk.tx_len : max;
  bt_sk_fifo_get(bt_sk.tx, &bt_sk.tx_head, &bt_sk.tx_len, data, n);
  if (n && bt_sk.txring && !bt_sk.closing)
    bt_sk_notify(bt_sk.txring);
  else
    lck_mtx_unlock(&bt_sk_lock);
  return n;
}
uint32_t fydetab_sk_session(void) {
  lck_mtx_lock(&bt_sk_lock);
  bool active = !bt_sk_io_status() && bt_sk.rxring && bt_sk.txring;
  uint32_t generation = active ? bt_sk.session : 0;
  lck_mtx_unlock(&bt_sk_lock);
  return generation;
}

/* Kernel pipe provider. */
static errno_t bt_sk_pre_connect(kern_nexus_provider_t prov __unused, proc_t p __unused,
                                 kern_nexus_t nexus __unused, nexus_port_t port __unused,
                                 kern_channel_t channel __unused, void **ctx __unused) {
  // XNU calls ring_init between pre_connect and connected. Reserve the
  // channel, but keep the UART worker out until the connection is live.
  kern_pbufpool_t pool = NULL;
  if (kern_nexus_get_pbufpool(nexus, NULL, &pool) || !pool)
    return ENXIO;
  lck_mtx_lock(&bt_sk_lock);
  bool valid = bt_sk.connected && !bt_sk.closing && !bt_sk.pending && pool == bt_sk.pool;
  if (valid) {
    bt_sk.pending = nexus;
    bt_sk.channel = channel;
  }
  lck_mtx_unlock(&bt_sk_lock);
  return valid ? 0 : EBUSY;
}
static errno_t bt_sk_connected(kern_nexus_provider_t prov __unused, kern_nexus_t nexus,
                               kern_channel_t channel __unused) {
  lck_mtx_lock(&bt_sk_lock);
  bool valid = bt_sk.connected && !bt_sk.closing && !bt_sk.nexus && bt_sk.txring &&
               bt_sk.rxring && bt_sk.pending == nexus && bt_sk.channel == channel;
  if (valid) {
    bt_sk.nexus = nexus;
    if (++bt_sk.session == 0)
      ++bt_sk.session;
  }
  lck_mtx_unlock(&bt_sk_lock);
  return valid ? 0 : ENXIO;
}
/* bluetoothd closes the control socket before destroying its channel when it turns off, so this
 * can arrive after bt_sk_disconnect finished. That channel no longer owns the transport state. */
static void bt_sk_pre_disconnect(kern_nexus_provider_t prov __unused, kern_nexus_t nexus,
                                 kern_channel_t channel __unused) {
  lck_mtx_lock(&bt_sk_lock);
  if (bt_sk.nexus != nexus || bt_sk.channel != channel) {
    lck_mtx_unlock(&bt_sk_lock);
    return;
  }
  bt_sk.closing = true;
  while (bt_sk.busy)
    (void)msleep(&bt_sk.busy, &bt_sk_lock, PZERO, "btsk", NULL);
  lck_mtx_unlock(&bt_sk_lock);
}
static void bt_sk_disconnected(kern_nexus_provider_t prov __unused, kern_nexus_t nexus,
                               kern_channel_t channel) {
  lck_mtx_lock(&bt_sk_lock);
  if (bt_sk.pending == nexus && bt_sk.channel == channel) {
    bt_sk.nexus = bt_sk.pending = NULL;
    bt_sk.channel = NULL;
  }
  lck_mtx_unlock(&bt_sk_lock);
}
static errno_t bt_sk_ring_init(kern_nexus_provider_t prov __unused, kern_nexus_t nexus __unused,
                               kern_channel_t channel __unused, kern_channel_ring_t ring, boolean_t is_tx,
                               void **ctx __unused) {
  lck_mtx_lock(&bt_sk_lock);
  if (bt_sk.pending != nexus || bt_sk.channel != channel || bt_sk.closing ||
      (is_tx ? bt_sk.txring : bt_sk.rxring)) {
    lck_mtx_unlock(&bt_sk_lock);
    return EBUSY;
  }
  if (is_tx)
    bt_sk.txring = ring;
  else
    bt_sk.rxring = ring;
  lck_mtx_unlock(&bt_sk_lock);

  return 0;
}
static void bt_sk_ring_fini(kern_nexus_provider_t prov __unused, kern_nexus_t nexus __unused,
                            kern_channel_ring_t ring) {
  lck_mtx_lock(&bt_sk_lock);
  if (bt_sk.pending != nexus) {
    lck_mtx_unlock(&bt_sk_lock);
    return;
  }
  if (bt_sk.txring == ring)
    bt_sk.txring = NULL;
  if (bt_sk.rxring == ring)
    bt_sk.rxring = NULL;
  bt_sk.nexus = NULL;
  while (bt_sk.busy)
    (void)msleep(&bt_sk.busy, &bt_sk_lock, PZERO, "btskfini", NULL);
  lck_mtx_unlock(&bt_sk_lock);
}
/* Host -> controller: whole slots into the TX FIFO; a slot that does not fit
 * stays in the ring until the UART owner drains the FIFO and notifies. */
static errno_t bt_sk_sync_tx(kern_nexus_provider_t prov __unused, kern_nexus_t nexus __unused,
                             kern_channel_ring_t ring, uint32_t flags __unused) {
  kern_channel_slot_t prev = NULL, slot;
  errno_t error = 0;
  lck_mtx_lock(&bt_sk_lock);
  error = bt_sk_io_status();
  if (bt_sk.nexus != nexus || ring != bt_sk.txring)
    error = ENOTCONN;
  if (error) {
    lck_mtx_unlock(&bt_sk_lock);
    return error;
  }
  for (slot = kern_channel_get_next_slot(ring, NULL, NULL); slot && !bt_sk.closing;
       slot = kern_channel_get_next_slot(ring, slot, NULL)) {
    kern_packet_t ph = kern_channel_slot_get_packet(ring, slot);
    if (ph) {
      kern_buflet_t buf = kern_packet_get_next_buflet(ph, NULL);
      uint32_t n = kern_packet_get_data_length(ph);
      if (!buf || !kern_buflet_get_data_address(buf) || n > bt_sk.spec[0] ||
          kern_buflet_get_data_offset(buf) > kern_buflet_get_data_limit(buf) ||
          n > kern_buflet_get_data_limit(buf) - kern_buflet_get_data_offset(buf)) {
        error = EPROTO;
        break;
      }
      if (n > BT_SK_FIFO - bt_sk.tx_len)
        break;
      const uint8_t *data =
          (const uint8_t *)kern_buflet_get_data_address(buf) + kern_buflet_get_data_offset(buf);
      bt_sk_fifo_put(bt_sk.tx, bt_sk.tx_head, &bt_sk.tx_len, data, n);
    }
    prev = slot;
  }
  if (prev) {
    kern_channel_advance_slot(ring, prev);
    (void)kern_channel_reclaim(ring);
  }

  lck_mtx_unlock(&bt_sk_lock);
  return error;
}
/* Controller -> host: the RX FIFO into freshly allocated slot packets. */
static errno_t bt_sk_sync_rx(kern_nexus_provider_t prov __unused, kern_nexus_t nexus,
                             kern_channel_ring_t ring, uint32_t flags __unused) {
  kern_channel_slot_t prev = NULL, slot;
  kern_pbufpool_t pool = NULL;
  if (kern_nexus_get_pbufpool(nexus, NULL, &pool) || !pool)
    return 0;
  lck_mtx_lock(&bt_sk_lock);
  errno_t error = bt_sk_io_status();
  if (bt_sk.nexus != nexus || ring != bt_sk.rxring)
    error = ENOTCONN;
  if (error) {
    lck_mtx_unlock(&bt_sk_lock);
    return error;
  }
  (void)kern_channel_reclaim(ring);
  for (slot = kern_channel_get_next_slot(ring, NULL, NULL); slot && bt_sk.rx_len && !bt_sk.closing;
       slot = kern_channel_get_next_slot(ring, slot, NULL)) {
    kern_packet_t ph = 0;
    if (kern_pbufpool_alloc_nosleep(pool, 1, &ph))
      break;
    kern_buflet_t buf = kern_packet_get_next_buflet(ph, NULL);
    uint32_t n = bt_sk.rx_len < bt_sk.spec[0] ? bt_sk.rx_len : bt_sk.spec[0];
    if (!buf || !kern_buflet_get_data_address(buf) || n > kern_buflet_get_data_limit(buf)) {
      kern_pbufpool_free(pool, ph);
      break;
    }
    uint32_t head = bt_sk.rx_head, length = bt_sk.rx_len;
    bt_sk_fifo_get(bt_sk.rx, &head, &length, kern_buflet_get_data_address(buf), n);
    kern_packet_clear_flow_uuid(ph);
    if (kern_buflet_set_data_offset(buf, 0) || kern_buflet_set_data_length(buf, n) ||
        kern_packet_finalize(ph) || kern_channel_slot_attach_packet(ring, slot, ph)) {
      kern_pbufpool_free(pool, ph);
      break;
    }
    bt_sk.rx_head = head;
    bt_sk.rx_len = length;
    prev = slot;
  }
  if (prev) {
    kern_channel_advance_slot(ring, prev);
  }
  lck_mtx_unlock(&bt_sk_lock);
  return 0;
}

static void bt_sk_destroy(nexus_controller_t ncd, const uuid_t provider, const uuid_t instance,
                          kern_pbufpool_t pool) {
  if (!uuid_is_null(instance))
    (void)kern_nexus_controller_free_provider_instance(ncd, instance);
  if (pool)
    kern_pbufpool_destroy(pool);
  if (!uuid_is_null(provider))
    (void)kern_nexus_controller_deregister_provider(ncd, provider);
  if (ncd)
    kern_nexus_controller_destroy(ncd);
}
static errno_t bt_sk_create(const uint32_t spec[3], pid_t pid, nexus_controller_t *ncdp, uuid_t provider,
                            uuid_t instance, kern_pbufpool_t *poolp) {
  nexus_controller_t ncd = NULL;
  nexus_attr_t attr = NULL;
  kern_pbufpool_t pool = NULL;
  uuid_t domain;
  uuid_clear(provider);
  uuid_clear(instance);
  errno_t e = kern_nexus_controller_create(&ncd);
  if (!e)
    e = kern_nexus_get_default_domain_provider(NEXUS_TYPE_KERNEL_PIPE, &domain);
  if (!e)
    e = kern_nexus_attr_create(&attr);
  if (!e)
    e = kern_nexus_attr_set(attr, NEXUS_ATTR_SLOT_BUF_SIZE, spec[0]);
  if (!e)
    e = kern_nexus_attr_set(attr, NEXUS_ATTR_TX_SLOTS, spec[1]);
  if (!e)
    e = kern_nexus_attr_set(attr, NEXUS_ATTR_RX_SLOTS, spec[2]);
  if (!e) {
    struct kern_nexus_provider_init init = {
        .nxpi_version = KERN_NEXUS_PROVIDER_CURRENT_VERSION,
        .nxpi_flags = NXPIF_VIRTUAL_DEVICE,
        .nxpi_pre_connect = bt_sk_pre_connect,
        .nxpi_connected = bt_sk_connected,
        .nxpi_pre_disconnect = bt_sk_pre_disconnect,
        .nxpi_disconnected = bt_sk_disconnected,
        .nxpi_ring_init = bt_sk_ring_init,
        .nxpi_ring_fini = bt_sk_ring_fini,
        .nxpi_sync_tx = bt_sk_sync_tx,
        .nxpi_sync_rx = bt_sk_sync_rx,
    };
    e = kern_nexus_controller_register_provider(ncd, domain, (const uint8_t *)"com.apple.uart.sk.bluetooth",
                                                &init, sizeof(init), attr, (uuid_t *)provider);
  }
  if (attr)
    kern_nexus_attr_destroy(attr);
  if (!e) {
    struct kern_pbufpool_init pp = {.kbi_version = KERN_PBUFPOOL_CURRENT_VERSION,
                                    .kbi_flags = KBIF_VIRTUAL_DEVICE | KBIF_QUANTUM,
                                    .kbi_packets = (spec[1] + spec[2]) * 2,
                                    .kbi_bufsize = spec[0],
                                    .kbi_max_frags = 1};
    (void)snprintf((char *)pp.kbi_name, sizeof(pp.kbi_name), "com.apple.kpipe.uart.bluetooth");
    e = kern_pbufpool_create(&pp, &pool, NULL);
  }
  if (!e) {
    struct kern_nexus_init init = {.nxi_version = KERN_NEXUS_CURRENT_VERSION, .nxi_tx_pbufpool = pool};
    e = kern_nexus_controller_alloc_provider_instance(ncd, provider, NULL, NULL, (uuid_t *)instance, &init);
  }
  if (!e) {
    nexus_port_t port = NEXUS_PORT_KERNEL_PIPE_CLIENT;
    e = kern_nexus_controller_bind_provider_instance(ncd, instance, &port, pid, NULL, NULL, 0,
                                                     NEXUS_BIND_PID);
  }
  if (e) {
    bt_sk_destroy(ncd, provider, instance, pool);
    return e;
  }
  *ncdp = ncd;
  *poolp = pool;
  return 0;
}

/* Kernel control. */
static errno_t bt_sk_connect(kern_ctl_ref ref __unused, struct sockaddr_ctl *sac, void **unitinfo) {
  // Only this release's system daemon can be the UART owner. Bind its
  // kernel-pipe port to the same process, not an anonymous channel.
  static const uuid_t daemon = {0x0f, 0x83, 0x63, 0x81, 0xd0, 0x7b, 0x36, 0xe4,
                                0x9d, 0xbb, 0x8a, 0x44, 0x78, 0x2b, 0x9c, 0x14};
  uuid_t image = {0};
  proc_getexecutableuuid(current_proc(), image, sizeof(image));
  if (uuid_compare(image, daemon) != 0) {
    static unsigned eperm_logged;
    if (++eperm_logged <= 8)
      printf("fydetab-bt: sk connect rejected pid=%d err=%d\n",
             proc_pid(current_proc()), EPERM);
    return EPERM;
  }
  lck_mtx_lock(&bt_sk_lock);
  if (bt_sk.boot || bt_sk.connected) {
    int boot = bt_sk.boot;
    int conn = bt_sk.connected ? 1 : 0;
    lck_mtx_unlock(&bt_sk_lock);
    static unsigned ebusy_logged;
    if (++ebusy_logged <= 8)
      printf("fydetab-bt: sk connect rejected pid=%d err=%d boot=%d conn=%d\n",
             proc_pid(current_proc()), EBUSY, boot, conn);
    return EBUSY;
  }
  bt_sk.owner = proc_selfpid();
  bt_sk.connected = true;
  bt_sk.closing = false;
  bt_sk.unit = sac->sc_unit;
  *unitinfo = &bt_sk;
  bt_sk_termios_default();
  lck_mtx_unlock(&bt_sk_lock);

  printf("fydetab-bt: sk connect unit=%u pid=%d\n", sac->sc_unit, proc_pid(current_proc()));

  return 0;
}
static errno_t bt_sk_disconnect(kern_ctl_ref ref __unused, u_int32_t unit, void *unitinfo __unused) {
  lck_mtx_lock(&bt_sk_lock);
  if (!bt_sk.connected || bt_sk.unit != unit) {
    lck_mtx_unlock(&bt_sk_lock);
    return 0;
  }
  bt_sk.closing = true;
  while (bt_sk.creating)
    (void)msleep(&bt_sk.creating, &bt_sk_lock, PZERO, "btskclose", NULL);
  while (bt_sk.busy)
    (void)msleep(&bt_sk.busy, &bt_sk_lock, PZERO, "btskclose", NULL);
  nexus_controller_t ncd = bt_sk.ncd;
  kern_pbufpool_t pool = bt_sk.pool;
  uuid_t provider, instance;
  uuid_copy(provider, bt_sk.provider);
  uuid_copy(instance, bt_sk.instance);
  bt_sk.ncd = NULL;
  bt_sk.pool = NULL;
  uuid_clear(bt_sk.provider);
  uuid_clear(bt_sk.instance);
  lck_mtx_unlock(&bt_sk_lock);
  if (ncd)
    bt_sk_destroy(ncd, provider, instance, pool);
  lck_mtx_lock(&bt_sk_lock);
  printf("fydetab-bt: sk disconnect unit=%u rx_dropped=%llu\n", unit, bt_sk.rx_dropped);
  bzero(bt_sk.rx, sizeof(bt_sk.rx));
  bzero(bt_sk.tx, sizeof(bt_sk.tx));
  bt_sk.owner = 0;
  bt_sk.connected = bt_sk.closing = false;
  bt_sk.nexus = bt_sk.pending = NULL;
  bt_sk.channel = NULL;
  /* A channel that outlives this session gets no more notifications; its ring_fini finds nothing to clear. */
  bt_sk.rxring = bt_sk.txring = NULL;
  bt_sk.rx_head = bt_sk.rx_len = bt_sk.tx_head = bt_sk.tx_len = 0;
  bt_sk.spec[0] = 2048;
  bt_sk.spec[1] = bt_sk.spec[2] = 16;
  lck_mtx_unlock(&bt_sk_lock);

  return 0;
}
static errno_t bt_sk_send(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused,
                          mbuf_t m, int flags __unused) {
  mbuf_freem(m);
  return EOPNOTSUPP;
}
static errno_t bt_sk_setopt(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused,
                            int opt, void *data, size_t len) {
  if ((uint32_t)opt == 0x800c5414u) { /* IOAOSSKYSETCHANNELSPEC */
    if (!data || len != 12)
      return EINVAL;
    const uint32_t *spec = data;
    lck_mtx_lock(&bt_sk_lock);
    if (!bt_sk.connected || bt_sk.closing || bt_sk.owner != proc_selfpid()) {
      lck_mtx_unlock(&bt_sk_lock);
      return ENXIO;
    }
    if (bt_sk.ncd) {
      lck_mtx_unlock(&bt_sk_lock);
      return 0;
    }
    if (bt_sk.creating) {
      lck_mtx_unlock(&bt_sk_lock);
      return EBUSY;
    }
    if (spec[0] != 1024 || spec[1] != 63 || spec[2] != 63) {
      lck_mtx_unlock(&bt_sk_lock);
      return EINVAL;
    }
    memcpy(bt_sk.spec, spec, 12);
    bt_sk.creating = true;
    lck_mtx_unlock(&bt_sk_lock);
    nexus_controller_t ncd = NULL;
    kern_pbufpool_t pool = NULL;
    uuid_t provider, instance;
    pid_t pid = proc_pid(current_proc());
    errno_t e = bt_sk_create(spec, pid, &ncd, provider, instance, &pool);
    lck_mtx_lock(&bt_sk_lock);
    bt_sk.creating = false;
    if (!e) {
      bt_sk.ncd = ncd;
      bt_sk.pool = pool;
      uuid_copy(bt_sk.provider, provider);
      uuid_copy(bt_sk.instance, instance);
    }
    wakeup(&bt_sk.creating);
    lck_mtx_unlock(&bt_sk_lock);

    printf("fydetab-bt: sk channel spec buf=%u slots=%u/%u pid=%d error=%d\n", spec[0], spec[1], spec[2], pid,
           e);
    return e ? ENXIO : 0;
  }
  if ((uint32_t)opt == 0x80487414u) { /* TIOCSETA */
    if (!data || len != sizeof(struct bt_termios64))
      return EINVAL;
    const struct bt_termios64 *t = data;
    /* The line is fixed at 8N1 RTS/CTS and the operating speed set in the bring-up. */
    bool ok = (t->cflag & (0x300 | 0x400 | 0x1000)) == 0x300 && (t->cflag & 0x30000) == 0x30000 &&
              t->ispeed == bt_sk_speed && t->ospeed == bt_sk_speed;
    printf("fydetab-bt: sk TIOCSETA cflag=%#llx speed=%llu/%llu %s\n", t->cflag, t->ispeed, t->ospeed,
           ok ? "accepted" : "unsupported");
    if (!ok)
      return EINVAL;
    lck_mtx_lock(&bt_sk_lock);
    bt_sk.termios = *t;
    lck_mtx_unlock(&bt_sk_lock);
    return 0;
  }
  return ENOPROTOOPT;
}
static errno_t bt_sk_getopt(kern_ctl_ref ref __unused, u_int32_t unit __unused, void *unitinfo __unused,
                            int opt, void *data, size_t *len) {
  if (!data || !len)
    return EINVAL;
  errno_t e = 0;
  lck_mtx_lock(&bt_sk_lock);
  if ((uint32_t)opt == 0x400c5413u) { /* channel spec */
    if (*len < 12)
      e = EINVAL;
    else {
      memcpy(data, bt_sk.spec, 12);
      *len = 12;
    }
  } else if ((uint32_t)opt == 0x40105412u) { /* nexus UUID */
    if (*len < sizeof(uuid_t))
      e = EINVAL;
    else if (!bt_sk.ncd)
      e = ENXIO;
    else {
      memcpy(data, bt_sk.instance, sizeof(uuid_t));
      *len = sizeof(uuid_t);
    }
  } else if ((uint32_t)opt == 0x40487413u) { /* TIOCGETA */
    if (*len < sizeof(struct bt_termios64))
      e = EINVAL;
    else {
      memcpy(data, &bt_sk.termios, sizeof(struct bt_termios64));
      *len = sizeof(struct bt_termios64);
    }
  } else
    e = ENOPROTOOPT;
  lck_mtx_unlock(&bt_sk_lock);
  return e;
}

static uint64_t bt_sk_after(uint64_t now, unsigned seconds) {
  uint64_t ticks;
  nanoseconds_to_absolutetime((uint64_t)seconds * NSEC_PER_SEC, &ticks);
  return now + ticks;
}

void fydetab_sk_begin(void) {
  lck_mtx_lock(&bt_sk_lock);
  bt_sk.boot = -1;
  bt_sk.started = mach_absolute_time();
  bt_sk.idle_deadline = bt_sk_after(bt_sk.started, 5);
  // From worker dispatch, including time before launchd preparation.
  // ROM <=4.323s + HCD 16.12s + baud 0.52s + Wi-Fi 2s + address 0.9s.
  bt_sk.hard_deadline = bt_sk_after(bt_sk.started, 24);
  lck_mtx_unlock(&bt_sk_lock);
}

void fydetab_sk_progress(void) {
  lck_mtx_lock(&bt_sk_lock);
  uint64_t now = mach_absolute_time();
  if (bt_sk.boot < 0 && now < bt_sk.idle_deadline && now < bt_sk.hard_deadline)
    bt_sk.idle_deadline = bt_sk_after(now, 5);
  lck_mtx_unlock(&bt_sk_lock);
}

/* 21H461 can exit on the first lookup if the address is missing. Wait only
 * for the kernel worker. Progress extends the idle limit, never the absolute
 * cap. Only a terminal result needs to wake us before the old deadline. */
int fydetab_sk_prelaunch(void) {
  uint64_t entered = mach_absolute_time(), wait_ns, age_ns;
  int error = 0;
  lck_mtx_lock(&bt_sk_lock);
  while (bt_sk.boot < 0) {
    uint64_t deadline = MIN(bt_sk.idle_deadline, bt_sk.hard_deadline);
    if (mach_absolute_time() >= deadline) {
      error = ETIMEDOUT;
      break;
    }
    error = msleep1(&bt_sk.boot, &bt_sk_lock, PZERO, "btinit", deadline);
    if (error && error != EWOULDBLOCK) break;
  }
  int status = bt_sk.boot < 0 ? error : bt_sk.boot;
  uint64_t now = mach_absolute_time();
  absolutetime_to_nanoseconds(now - entered, &wait_ns);
  absolutetime_to_nanoseconds(bt_sk.hard_deadline ? now - bt_sk.started : 0, &age_ns);
  lck_mtx_unlock(&bt_sk_lock);
  printf("fydetab-bt: prelaunch status=%d wait_ms=%u age_ms=%u\n", status,
         (unsigned)(wait_ns / 1000000u), (unsigned)(age_ns / 1000000u));
  return status;
}

static int bt_sk_boot_sysctl SYSCTL_HANDLER_ARGS {
  int result, error = 0;
  lck_mtx_lock(&bt_sk_lock);
  uint64_t deadline = bt_sk_after(mach_absolute_time(), 20);
  while (bt_sk.boot < 0) {
    if (mach_absolute_time() >= deadline) {
      error = EWOULDBLOCK;
      break;
    }
    error = msleep1(&bt_sk.boot, &bt_sk_lock, PZERO | PCATCH, "btboot", deadline);
    if (error && error != EWOULDBLOCK)
      break;
  }
  result = bt_sk.boot;
  lck_mtx_unlock(&bt_sk_lock);
  printf("fydetab-bt: bootstrap status=%d wait=%d\n", result, error);
  return error ? error : SYSCTL_OUT(req, &result, sizeof(result));
}
SYSCTL_PROC(_kern, OID_AUTO, fydetab_bt_boot, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
            bt_sk_boot_sysctl, "I", "AP6275P UART readiness");
SYSCTL_STRING(_kern, OID_AUTO, fydetab_bt_firmware, CTLFLAG_RD | CTLFLAG_LOCKED, bt_sk.firmware,
              sizeof(bt_sk.firmware), "AP6275P version");

int fydetab_sk_register(uint32_t baud) {
  bt_sk_speed = baud;
  struct kern_ctl_reg reg = {.ctl_flags = CTL_FLAG_REG_SOCK_STREAM,
                             .ctl_connect = bt_sk_connect,
                             .ctl_disconnect = bt_sk_disconnect,
                             .ctl_send = bt_sk_send,
                             .ctl_setopt = bt_sk_setopt,
                             .ctl_getopt = bt_sk_getopt};
  strlcpy(reg.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(reg.ctl_name));
  return ctl_register(&reg, &bt_sk.ctl);
}
void fydetab_sk_result(int error, const char *firmware) {
  lck_mtx_lock(&bt_sk_lock);
  if (firmware)
    strlcpy(bt_sk.firmware, firmware, sizeof(bt_sk.firmware));
  bt_sk.boot = error;
  lck_mtx_unlock(&bt_sk_lock);
  wakeup(&bt_sk.boot);
}
void fydetab_sk_resetting(void) {
  lck_mtx_lock(&bt_sk_lock);
  bt_sk.boot = -1;
  lck_mtx_unlock(&bt_sk_lock);
}
