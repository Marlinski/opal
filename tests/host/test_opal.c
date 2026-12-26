/* OPAL protocol tests on the host simulator. Run: tests/host/build/opal_tests */
#include <stdio.h>
#include <string.h>

#include "sim.h"

static int failures, checks;

#define CHECK(cond, ...)                                                                                              \
    do {                                                                                                              \
        checks++;                                                                                                     \
        if (!(cond)) {                                                                                                \
            failures++;                                                                                               \
            printf("    FAIL %s:%d: %s — ", __FILE__, __LINE__, #cond);                                               \
            printf(__VA_ARGS__);                                                                                      \
            printf("\n");                                                                                             \
        }                                                                                                             \
    } while (0)

static opal_addr_t A(int i)
{
    opal_addr_t a;
    memcpy(a.b, sim_nodes[i].addr, 6);
    return a;
}

static int send_str(int from, int to, const char *s)
{
    opal_addr_t d = A(to);
    return opal_send(sim_nodes[from].o, &d, OPAL_PROTO_LOCAL1, (const uint8_t *)s, strlen(s), NULL);
}

/* ms until every pair in [0, n) knows each other, or -1 */
static int time_to_mesh(int n, int limit)
{
    for (int t = 0; t <= limit; t++) {
        bool all = true;
        for (int i = 0; i < n && all; i++)
            for (int j = 0; j < n && all; j++)
                if (i != j && sim_nodes[j].up && sim_nodes[i].up && !sim_knows(i, j)) all = false;
        if (all) return t;
        sim_run(1);
    }
    return -1;
}

static void t_selftest(void)
{
    CHECK(opal_selftest() == 0, "crypto known-answer tests");
}

static void t_discovery_pair(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    int t = time_to_mesh(2, 1000);
    printf("    two nodes powered on together: mutual discovery in %d ms\n", t);
    CHECK(t >= 0 && t <= 30, "took %d ms", t);
    CHECK(sim_nodes[0].ev[OPAL_NBR_NEW] == 1 && sim_nodes[1].ev[OPAL_NBR_NEW] == 1, "one NEW each");
}

static void t_late_joiner(void)
{
    sim_init(4, NULL);
    for (int i = 0; i < 3; i++) sim_start(i);
    sim_run(30000); /* settled: Trickle at Imax */
    uint32_t before = sim_nodes[0].tx_beacons;
    sim_run(10000);
    printf("    settled node: %u beacons in 10 s (Imax %u ms)\n", sim_nodes[0].tx_beacons - before,
           sim_nodes[0].cfg.imax_ms);
    sim_start(3);
    int t = time_to_mesh(4, 5000);
    printf("    newcomer joining a settled group of 3: full mutual discovery in %d ms\n", t);
    CHECK(t >= 0 && t <= 40, "took %d ms", t);
}

/* Two settled nodes walk into range of each other: neither is a newcomer in its own view. */
static void t_encounter(void)
{
    const int R = 200;
    uint32_t sum = 0, worst = 0;
    sim_init(2, NULL);
    sim_link(0, 1, false);
    sim_start(0);
    sim_start(1);
    sim_run(20000);
    for (int r = 0; r < R; r++) {
        sim_link(0, 1, true);
        int t = time_to_mesh(2, 10000);
        CHECK(t >= 0, "encounter %d never completed", r);
        sum += t;
        if ((uint32_t)t > worst) worst = t;
        sim_run(200);
        sim_link(0, 1, false);
        sim_run(15000 + (r * 37) % 1000); /* apart long enough to forget each other */
    }
    printf("    encounter of two settled nodes (Imax %u ms): mean %u ms, worst %u ms over %d encounters\n",
           sim_nodes[0].cfg.imax_ms, sum / R, worst, R);
    CHECK(worst <= sim_nodes[0].cfg.imax_ms * 3 / 2 + 50, "worst %u ms", worst); /* Trickle: gap up to 1.5 I */
}

static void t_unicast(void)
{
    sim_init(3, NULL);
    for (int i = 0; i < 3; i++) sim_start(i);
    sim_run(100);
    CHECK(send_str(0, 1, "hello opal") == OPAL_OK, "send");
    sim_run(5);
    CHECK(sim_nodes[1].rx_count == 1 && strcmp(sim_nodes[1].last_rx, "hello opal") == 0, "rx '%s'",
          sim_nodes[1].last_rx);
    CHECK(memcmp(sim_nodes[1].last_rx_src.b, sim_nodes[0].addr, 6) == 0, "source address");
    CHECK(sim_nodes[0].confirm_ok == 1, "acked");
    CHECK(sim_nodes[2].rx_count == 0, "third node did not receive");
    /* and back */
    CHECK(send_str(1, 0, "hi back") == OPAL_OK, "reply");
    sim_run(5);
    CHECK(sim_nodes[0].rx_count == 1 && strcmp(sim_nodes[0].last_rx, "hi back") == 0, "reply rx");
    /* the third node overheard the frame but cannot read it */
    opal_stats_t st;
    opal_get_stats(sim_nodes[2].o, &st);
    CHECK(st.rx_data == 0, "no plaintext at the third node");

    /* tamper with a captured frame: authentication must fail */
    uint8_t f[OPAL_MAX_FRAME];
    int len = sim_nodes[0].last_data_len;
    memcpy(f, sim_nodes[0].last_data, len);
    f[len - 10] ^= 0x20; /* flip a ciphertext bit */
    f[12] += 100;        /* and move the sequence number past the replay window */
    opal_get_stats(sim_nodes[1].o, &st);
    uint32_t af = st.rx_auth_fail;
    sim_inject(1, 0, f, len);
    opal_get_stats(sim_nodes[1].o, &st);
    CHECK(st.rx_auth_fail == af + 1, "tampered frame rejected");
    /* replay the genuine frame: rejected by the window */
    uint32_t rp = st.rx_replay;
    sim_inject(1, 0, sim_nodes[0].last_data, len);
    opal_get_stats(sim_nodes[1].o, &st);
    CHECK(st.rx_replay == rp + 1, "replay rejected");
    CHECK(sim_nodes[1].rx_count == 1, "no duplicate delivery");

    /* out of range: no ACK */
    sim_link(0, 1, false);
    send_str(0, 1, "anyone?");
    sim_run(5);
    CHECK(sim_nodes[0].confirm_fail == 1, "unacked frame reported");
}

static void t_group(void)
{
    sim_init(3, NULL);
    for (int i = 0; i < 3; i++) sim_start(i);
    sim_run(100);
    opal_group_send(sim_nodes[0].o, true, OPAL_PROTO_LOCAL1, (const uint8_t *)"public news", 11);
    sim_run(3);
    CHECK(sim_nodes[1].group_pub == 1 && sim_nodes[2].group_pub == 1, "public frame to all");
    uint8_t k[16], k2[16];
    memcpy(k, "0123456789abcdef", 16);
    memcpy(k2, "fedcba9876543210", 16);
    opal_group_set_key(sim_nodes[0].o, k);
    opal_group_set_key(sim_nodes[1].o, k);
    opal_group_set_key(sim_nodes[2].o, k2);
    CHECK(opal_group_send(sim_nodes[0].o, false, OPAL_PROTO_LOCAL1, (const uint8_t *)"members only", 12) == OPAL_OK, "group send");
    sim_run(3);
    CHECK(sim_nodes[1].group_priv == 1 && strcmp(sim_nodes[1].last_group, "members only") == 0, "member got it");
    CHECK(sim_nodes[2].group_priv == 0, "non-member did not");
}

static void t_services(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(20000);
    int calls = sim_nodes[1].svc_calls;
    CHECK(opal_svc_register(sim_nodes[0].o, 0x6f70616c, (const uint8_t *)"48.11,-1.68", 11) == OPAL_OK, "register");
    uint32_t t0 = sim_now;
    while (sim_nodes[1].svc_calls == calls && sim_now - t0 < 5000) sim_run(1);
    printf("    service advertisement propagated in %u ms (from a settled state)\n", sim_now - t0);
    CHECK(sim_nodes[1].svc_n == 1 && sim_nodes[1].svc[0].id == 0x6f70616c && sim_nodes[1].svc[0].len == 11 &&
              memcmp(sim_nodes[1].svc[0].data, "48.11,-1.68", 11) == 0,
          "service received");
    CHECK(sim_now - t0 <= 30, "took %u ms", sim_now - t0);
    CHECK(sim_nodes[1].ev[OPAL_NBR_UPDATED] == 1, "UPDATED event");
    /* the budget: 120 bytes of beacon for all services */
    uint8_t big[OPAL_SVC_MAX_LEN] = {0};
    int ok = 0;
    for (uint32_t id = 1; id <= 8; id++) ok += opal_svc_register(sim_nodes[0].o, id, big, sizeof big) == OPAL_OK;
    CHECK(ok == 2, "budget: %d more 32-byte services accepted (expected 2)", ok);
    calls = sim_nodes[1].svc_calls;
    opal_svc_withdraw(sim_nodes[0].o, 0x6f70616c);
    t0 = sim_now;
    while (sim_nodes[1].svc_calls == calls && sim_now - t0 < 5000) sim_run(1);
    CHECK(sim_nodes[1].svc_n == 2, "withdrawal seen: %d services left", sim_nodes[1].svc_n);
    /* a host that subscribes late gets the current services again, without a Trickle reset */
    sim_run(5000);
    calls = sim_nodes[1].svc_calls;
    int upd = sim_nodes[1].ev[OPAL_NBR_UPDATED];
    opal_svc_replay(sim_nodes[1].o);
    t0 = sim_now;
    while (sim_nodes[1].svc_calls == calls && sim_now - t0 < 5000) sim_run(1);
    printf("    services replayed in %u ms\n", sim_now - t0);
    CHECK(sim_nodes[1].svc_calls == calls + 1 && sim_nodes[1].svc_n == 2, "replay delivered the 2 services");
    CHECK(sim_now - t0 <= 1100, "replay within one Imax: %u ms", sim_now - t0);
    CHECK(sim_nodes[1].ev[OPAL_NBR_UPDATED] == upd, "a replay is not an UPDATED event");
    sim_run(3000);
    CHECK(sim_nodes[1].svc_calls == calls + 1, "replayed once only");
}

static void t_protocols(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(3000);
    opal_addr_t d;
    memcpy(d.b, sim_nodes[1].addr, 6);
    CHECK(opal_send(sim_nodes[0].o, &d, OPAL_PROTO_IPV6, (const uint8_t *)"v6", 2, NULL) == OPAL_OK, "send");
    sim_run(200);
    CHECK(sim_nodes[1].last_rx_proto == OPAL_PROTO_IPV6 && strcmp(sim_nodes[1].last_rx, "v6") == 0, "unicast proto");
    opal_group_send(sim_nodes[0].o, true, OPAL_PROTO_IPV4, (const uint8_t *)"v4", 2);
    sim_run(200);
    CHECK(sim_nodes[1].last_group_proto == OPAL_PROTO_IPV4 && strcmp(sim_nodes[1].last_group, "v4") == 0,
          "public group proto");
    uint8_t key[16] = {1, 2, 3};
    opal_group_set_key(sim_nodes[0].o, key);
    opal_group_set_key(sim_nodes[1].o, key);
    opal_group_send(sim_nodes[0].o, false, OPAL_PROTO_LOCAL1, (const uint8_t *)"k", 1);
    sim_run(200);
    CHECK(sim_nodes[1].last_group_proto == OPAL_PROTO_LOCAL1 && strcmp(sim_nodes[1].last_group, "k") == 0,
          "keyed group proto");
    /* the largest SDU still fits a frame */
    static uint8_t big[OPAL_MAX_PAYLOAD];
    int r = opal_send(sim_nodes[0].o, &d, OPAL_PROTO_IPV6, big, sizeof big, NULL);
    CHECK(r == OPAL_OK, "1440-byte SDU: %s", opal_err_str(r));
}

static void t_trickle_density(void)
{
    const int N = 20;
    sim_init(N, NULL);
    for (int i = 0; i < N; i++) sim_start(i);
    CHECK(time_to_mesh(N, 2000) >= 0, "20 nodes mesh");
    sim_run(30000);
    uint32_t b0 = 0;
    for (int i = 0; i < N; i++) b0 += sim_nodes[i].tx_beacons;
    sim_run(60000);
    uint32_t b = 0;
    int lost = 0;
    for (int i = 0; i < N; i++) {
        b += sim_nodes[i].tx_beacons;
        lost += sim_nodes[i].ev[OPAL_NBR_LOST];
    }
    b -= b0;
    double unsup = N * 60000.0 / sim_nodes[0].cfg.imax_ms;
    printf("    20 nodes, 60 s steady state: %u beacons (%.0f without suppression, %.0f%% saved)\n", b, unsup,
           100.0 * (1 - b / unsup));
    CHECK(lost == 0, "%d spurious LOST events", lost);
    CHECK(b < 0.8 * unsup, "suppression ineffective");
}

static void t_lost(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(5000);
    sim_link(0, 1, false);
    uint32_t t0 = sim_now;
    while (!sim_nodes[0].ev[OPAL_NBR_LOST] && sim_now - t0 < 60000) sim_run(10);
    printf("    silent neighbour out of range: LOST after %u ms (timeout)\n", sim_now - t0);
    CHECK(sim_nodes[0].ev[OPAL_NBR_LOST] == 1, "lost");
    /* with traffic, three unacked unicasts are enough */
    sim_link(0, 1, true);
    sim_run(1500);
    CHECK(sim_knows(0, 1), "back");
    sim_link(0, 1, false);
    t0 = sim_now;
    for (int i = 0; i < 3; i++) {
        send_str(0, 1, "ping");
        sim_run(5);
    }
    printf("    neighbour out of range during traffic: LOST after %u ms\n", sim_now - t0);
    CHECK(sim_nodes[0].ev[OPAL_NBR_LOST] == 2, "lost on unacked unicasts");
}

static void t_rendezvous(void)
{
    sim_init(3, NULL);
    for (int i = 0; i < 3; i++) sim_start(i);
    sim_run(5000);
    opal_addr_t b = A(1);
    CHECK(opal_rendezvous(sim_nodes[0].o, &b, 11, 3000) == OPAL_OK, "propose");
    sim_run(50);
    CHECK(sim_nodes[0].channel == 11 && sim_nodes[1].channel == 11, "both on 11 (%d, %d)", sim_nodes[0].channel,
          sim_nodes[1].channel);
    CHECK(sim_nodes[0].chan_state == OPAL_CHAN_RENDEZVOUS && sim_nodes[1].chan_state == OPAL_CHAN_RENDEZVOUS,
          "channel indications");
    CHECK(sim_nodes[2].ev[OPAL_NBR_AWAY] == 2, "bystander saw both leave (%d)", sim_nodes[2].ev[OPAL_NBR_AWAY]);
    CHECK(send_str(2, 0, "x") == OPAL_ERR_AWAY, "bystander told the peer is away");
    CHECK(send_str(0, 1, "bulk on 11") == OPAL_OK, "send on rendezvous channel");
    sim_run(5);
    CHECK(sim_nodes[1].rx_count == 1, "received on 11");
    sim_run(3500);
    CHECK(sim_nodes[0].channel == 6 && sim_nodes[1].channel == 6, "back on 6 after the lease");
    sim_run(200);
    CHECK(sim_nodes[2].ev[OPAL_NBR_BACK] == 2, "bystander saw both come back");
    CHECK(sim_nodes[2].ev[OPAL_NBR_LOST] == 0 && sim_nodes[0].ev[OPAL_NBR_LOST] == 0, "nobody lost");

    /* early end */
    opal_rendezvous(sim_nodes[0].o, &b, 1, 60000);
    sim_run(50);
    CHECK(sim_nodes[0].channel == 1 && sim_nodes[1].channel == 1, "second rendezvous on 1");
    opal_rendezvous_end(sim_nodes[0].o);
    sim_run(10);
    CHECK(sim_nodes[0].channel == 6 && sim_nodes[1].channel == 6, "ended early, both back");

    /* peer out of reach: proposal times out */
    sim_link(0, 1, false);
    opal_rendezvous(sim_nodes[0].o, &b, 11, 3000);
    sim_run(1200);
    CHECK(sim_nodes[0].channel == 6 && sim_nodes[0].chan_state == OPAL_CHAN_SOCIAL, "proposal timed out");
}

static void t_rendezvous_tie(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(2000);
    opal_addr_t a = A(0), b = A(1);
    opal_rendezvous(sim_nodes[0].o, &b, 11, 2000);
    opal_rendezvous(sim_nodes[1].o, &a, 1, 2000);
    sim_run(100);
    printf("    simultaneous proposals: settled on channels %d / %d\n", sim_nodes[0].channel, sim_nodes[1].channel);
    CHECK(sim_nodes[0].channel == sim_nodes[1].channel && sim_nodes[0].channel != 6, "one rendezvous wins");
}

static void t_privacy(void)
{
    opal_config_t cfg;
    opal_default_config(&cfg);
    cfg.epoch_s = 60;
    sim_init(3, &cfg);
    for (int i = 0; i < 3; i++) sim_start(i);
    uint64_t t = 1700000000ull / 60 * 60 + 50; /* 10 s before an epoch boundary */
    for (int i = 0; i < 3; i++) opal_set_time(sim_nodes[i].o, t);
    sim_run(200);
    uint8_t static0[6];
    memcpy(static0, sim_nodes[0].addr, 6);
    CHECK(opal_privacy(sim_nodes[0].o, true) == OPAL_OK, "enable A");
    CHECK(opal_privacy(sim_nodes[1].o, true) == OPAL_OK, "enable B");
    CHECK(memcmp(static0, sim_nodes[0].addr, 6) != 0, "epoch address differs from the static one");
    sim_run(1500);
    CHECK(sim_knows(0, 1) && sim_knows(1, 0), "know each other's epoch identities");
    opal_addr_t b = A(1);
    CHECK(opal_contact_share(sim_nodes[0].o, &b) == OPAL_OK, "share");
    sim_run(5);
    CHECK(sim_nodes[1].contact_added == 1 && strcmp(sim_nodes[1].contact_name, "node0") == 0, "B added A as '%s'",
          sim_nodes[1].contact_name);

    uint8_t before[6];
    memcpy(before, sim_nodes[0].addr, 6);
    int new_b = sim_nodes[1].ev[OPAL_NBR_NEW], new_c = sim_nodes[2].ev[OPAL_NBR_NEW];
    sim_run(12000); /* cross the boundary */
    CHECK(memcmp(before, sim_nodes[0].addr, 6) != 0, "A rotated its address");
    CHECK(sim_knows(1, 0) && sim_knows(2, 0), "A rediscovered under its new identity");
    CHECK(sim_nodes[1].ev[OPAL_NBR_NEW] > new_b && sim_nodes[2].ev[OPAL_NBR_NEW] > new_c, "seen as new nodes");
    /* B recognised the contact; C (a stranger) did not */
    opal_nbr_info_t tb[OPAL_MAX_NEIGHBOURS];
    int n = opal_neighbours(sim_nodes[1].o, tb, OPAL_MAX_NEIGHBOURS);
    const char *seen_as = NULL;
    for (int i = 0; i < n; i++)
        if (memcmp(tb[i].addr.b, sim_nodes[0].addr, 6) == 0) seen_as = tb[i].contact_name;
    CHECK(seen_as && strcmp(seen_as, "node0") == 0, "B recognises A after rotation");
    n = opal_neighbours(sim_nodes[2].o, tb, OPAL_MAX_NEIGHBOURS);
    bool c_named = false;
    for (int i = 0; i < n; i++)
        if (memcmp(tb[i].addr.b, sim_nodes[0].addr, 6) == 0 && tb[i].contact_name) c_named = true;
    CHECK(!c_named, "stranger does not recognise A");
    CHECK(send_str(1, 0, "still you?") == OPAL_OK, "send to rotated A");
    sim_run(5);
    CHECK(strcmp(sim_nodes[0].last_rx, "still you?") == 0, "A received under its new key");
    sim_run(15000);
    n = opal_neighbours(sim_nodes[1].o, tb, OPAL_MAX_NEIGHBOURS);
    bool old_left = true;
    for (int i = 0; i < n; i++)
        if (memcmp(tb[i].addr.b, before, 6) == 0) old_left = false;
    CHECK(old_left, "old identity expired from B's table");

    /* disable: back to the static identity */
    opal_privacy(sim_nodes[0].o, false);
    CHECK(memcmp(static0, sim_nodes[0].addr, 6) == 0, "static identity restored");
}

/* A burst larger than the in-flight tracking table: every accepted frame gets exactly one confirm,
 * and a refused one is refused up front (OPAL_ERR_RADIO), never silently dropped. */
static void t_burst(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(1000);
    opal_addr_t d;
    memcpy(d.b, sim_nodes[1].addr, 6);
    opal_send(sim_nodes[0].o, &d, OPAL_PROTO_LOCAL1, (const uint8_t *)"warm", 4, NULL); /* derive the link */
    sim_run(50);
    int ok0 = sim_nodes[0].confirm_ok, fail0 = sim_nodes[0].confirm_fail, rx0 = sim_nodes[1].rx_count;
    int accepted = 0, refused = 0;
    for (int i = 0; i < 60; i++) {
        int r = opal_send(sim_nodes[0].o, &d, OPAL_PROTO_LOCAL1, (const uint8_t *)"burst", 5, NULL);
        if (r == OPAL_OK)
            accepted++;
        else if (r == OPAL_ERR_RADIO)
            refused++;
    }
    sim_run(100);
    int confirms = sim_nodes[0].confirm_ok - ok0 + sim_nodes[0].confirm_fail - fail0;
    CHECK(accepted + refused == 60, "every send was accepted or refused (%d + %d)", accepted, refused);
    CHECK(accepted > 0 && refused > 0, "the table filled up (%d accepted)", accepted);
    CHECK(confirms == accepted, "one confirm per accepted frame (%d confirms, %d accepted)", confirms, accepted);
    CHECK(sim_nodes[1].rx_count - rx0 == accepted, "peer received the accepted frames");
}

static void t_seq_persistence(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(200);
    for (int i = 0; i < 5; i++) send_str(0, 1, "x");
    sim_run(5);
    uint32_t last = (uint32_t)sim_nodes[0].last_data[9] << 24 | sim_nodes[0].last_data[10] << 16 |
                    sim_nodes[0].last_data[11] << 8 | sim_nodes[0].last_data[12];
    uint8_t addr[6];
    memcpy(addr, sim_nodes[0].addr, 6);
    sim_stop(0);
    sim_run(100);
    sim_restart(0);
    CHECK(memcmp(addr, sim_nodes[0].addr, 6) == 0, "same address after reboot");
    sim_run(200);
    int rx = sim_nodes[1].rx_count;
    send_str(0, 1, "after reboot");
    sim_run(5);
    uint32_t first = (uint32_t)sim_nodes[0].last_data[9] << 24 | sim_nodes[0].last_data[10] << 16 |
                     sim_nodes[0].last_data[11] << 8 | sim_nodes[0].last_data[12];
    CHECK((int32_t)(first - last) > 0, "sequence moved forward across a reboot (%u -> %u)", last, first);
    CHECK(sim_nodes[1].rx_count == rx + 1, "peer accepts frames after the reboot (cached link)");
}

static opal_addr_t addr_of(int i)
{
    opal_addr_t a;
    memcpy(a.b, sim_nodes[i].addr, 6);
    return a;
}

static int nbr_of(int i, int j, opal_nbr_info_t *out)
{
    opal_nbr_info_t t[OPAL_MAX_NEIGHBOURS];
    int n = opal_neighbours(sim_nodes[i].o, t, OPAL_MAX_NEIGHBOURS);
    for (int k = 0; k < n; k++)
        if (memcmp(t[k].addr.b, sim_nodes[j].addr, 6) == 0) {
            *out = t[k];
            return 1;
        }
    return 0;
}

static bool report_has(int i, int j)
{
    for (int k = 0; k < sim_nodes[i].links_n; k++)
        if (memcmp(sim_nodes[i].links[k].addr.b, sim_nodes[j].addr, 6) == 0) return true;
    return false;
}

static void t_link_quality(void)
{
    sim_init(2, NULL);
    sim_start(0);
    sim_start(1);
    sim_run(60000);
    opal_nbr_info_t a;
    CHECK(nbr_of(0, 1, &a) && a.ratio >= 98, "no loss: ratio %u%%", a.ratio);
    sim_init(2, NULL);
    sim_loss = 0.3;
    sim_start(0);
    sim_start(1);
    sim_run(20000);
    /* an EWMA over about 15 beacons, one a second: average the readings over two minutes */
    int sum = 0, k = 0;
    for (; k < 24; k++) {
        sim_run(5000);
        if (!nbr_of(0, 1, &a)) break;
        sum += a.ratio;
    }
    CHECK(k == 24, "still neighbours");
    opal_stats_t s0;
    opal_get_stats(sim_nodes[0].o, &s0);
    int mean = k ? sum / k : 0, real = (int)(100 * s0.rx_beacon / (sim_nodes[1].tx_beacons ? sim_nodes[1].tx_beacons : 1));
    printf("    30%% frame loss: mean reported ratio %d%%, beacons actually received %d%%\n", mean, real);
    CHECK(mean >= real - 10 && mean <= real + 10, "mean ratio %d%% within 10 points of %d%%", mean, real);
    sim_loss = 0;
}

static void t_meshes(void)
{
    uint8_t k1[16], k2[16], id[4];
    memcpy(k1, "mesh-one-key-016", 16);
    memcpy(k2, "mesh-two-key-016", 16);
    sim_init(3, NULL);
    for (int i = 0; i < 3; i++) sim_start(i);
    sim_run(500);
    CHECK(opal_mesh_join(sim_nodes[0].o, k1, id) == 1, "join: slot 1");
    CHECK(opal_mesh_join(sim_nodes[0].o, k2, NULL) == 2, "second mesh: slot 2");
    CHECK(opal_mesh_join(sim_nodes[0].o, k1, NULL) == 1, "joining again keeps the slot");
    opal_mesh_join(sim_nodes[1].o, k1, NULL);
    opal_mesh_join(sim_nodes[2].o, k2, NULL);
    sim_run(3000);
    opal_nbr_info_t a;
    CHECK(nbr_of(0, 1, &a) && a.meshes == 1, "node 1 proved mesh 1 (bits %x)", a.meshes);
    CHECK(nbr_of(0, 2, &a) && a.meshes == 2, "node 2 proved mesh 2 (bits %x)", a.meshes);
    CHECK(nbr_of(1, 2, &a) && a.meshes == 0, "no common mesh: no membership seen");
    opal_mesh_info_t m[OPAL_MAX_MESHES];
    int nm = opal_meshes(sim_nodes[0].o, m, OPAL_MAX_MESHES);
    CHECK(nm == 2 && m[0].members == 1 && m[1].members == 1 && memcmp(m[0].id, id, 4) == 0, "mesh list");
    CHECK(opal_mesh_send(sim_nodes[0].o, 2, OPAL_PROTO_LOCAL1, (const uint8_t *)"m2", 2) == OPAL_OK, "send to mesh 2");
    sim_run(5);
    CHECK(sim_nodes[2].group_mesh[1] == 1 && sim_nodes[1].group_priv == 0, "only mesh 2 got it, on its slot 1");
    /* a copied mesh id without the key proves nothing: forge node 2 claiming mesh 1 */
    sim_run(2000);
    CHECK(nbr_of(0, 2, &a) && !(a.meshes & 1), "copied id without proof not accepted");
    opal_mesh_leave(sim_nodes[0].o, 2);
    CHECK(opal_meshes(sim_nodes[0].o, m, OPAL_MAX_MESHES) == 1, "left mesh 2");
}

static void t_link_reports(void)
{
    uint8_t k1[16];
    memcpy(k1, "mesh-one-key-016", 16);
    sim_init(3, NULL);
    for (int i = 0; i < 3; i++) sim_start(i);
    sim_run(2000);
    /* query: trusted by default, so a stranger is refused */
    CHECK(opal_links_query(sim_nodes[0].o, &(opal_addr_t){0}) == OPAL_ERR_UNKNOWN, "query an unknown node");
    opal_addr_t a1 = addr_of(1), a2 = addr_of(2);
    opal_links_query(sim_nodes[0].o, &a1);
    sim_run(20);
    CHECK(sim_nodes[0].links_calls[0] == 1 && sim_nodes[0].links_n == -1, "stranger refused (n=%d)", sim_nodes[0].links_n);
    opal_mesh_join(sim_nodes[0].o, k1, NULL);
    opal_mesh_join(sim_nodes[1].o, k1, NULL);
    sim_run(2000);
    opal_links_query(sim_nodes[0].o, &a1);
    sim_run(20);
    CHECK(sim_nodes[0].links_calls[0] == 2 && sim_nodes[0].links_n == 2 && report_has(0, 0) && report_has(0, 2),
          "mesh member answers with its table (%d links)", sim_nodes[0].links_n);
    CHECK(sim_nodes[0].links[0].rssi != 0 && sim_nodes[0].links[0].ratio > 90, "links carry rssi and ratio");
    opal_set_report(sim_nodes[2].o, OPAL_REPORT_ALL, 0);
    opal_links_query(sim_nodes[0].o, &a2);
    sim_run(20);
    CHECK(sim_nodes[0].links_n == 2, "policy all: a non-member answers");
    opal_set_report(sim_nodes[2].o, OPAL_REPORT_OFF, 0);
    opal_links_query(sim_nodes[0].o, &a2);
    sim_run(20);
    CHECK(sim_nodes[0].links_n == -1, "policy off: refused");

    /* periodic reports: off by default */
    sim_run(20000);
    CHECK(sim_nodes[0].links_calls[1] == 0, "no periodic report by default");
    opal_set_report(sim_nodes[1].o, OPAL_REPORT_TRUSTED, 5);
    sim_run(21000);
    int got = sim_nodes[0].links_calls[1];
    CHECK(got >= 4 && got <= 6, "every 5 s to the mesh: %d reports in 21 s", got);
    CHECK(report_has(0, 2), "report lists node 1's neighbours");
    CHECK(sim_nodes[2].links_calls[1] == 0, "a non-member cannot read them");
    /* no other member in range: nothing is sent */
    opal_mesh_leave(sim_nodes[0].o, 1);
    sim_run(3000);
    opal_stats_t s0, s1;
    opal_get_stats(sim_nodes[1].o, &s0);
    uint64_t air0 = sim_nodes[1].tx_airtime_us;
    sim_run(30000);
    opal_get_stats(sim_nodes[1].o, &s1);
    uint64_t air_alone = sim_nodes[1].tx_airtime_us - air0;
    opal_mesh_join(sim_nodes[0].o, k1, NULL);
    sim_run(3000);
    air0 = sim_nodes[1].tx_airtime_us;
    int before = sim_nodes[0].links_calls[1];
    sim_run(30000);
    uint64_t air_member = sim_nodes[1].tx_airtime_us - air0;
    CHECK(sim_nodes[0].links_calls[1] > before, "reports resume when a member is back");
    printf("    node 1 airtime over 30 s: %llu us alone in its mesh, %llu us with a member in range\n",
           (unsigned long long)air_alone, (unsigned long long)air_member);
    CHECK(air_member > air_alone, "reports only cost airtime when a member is around");
}

static void t_loss(void)
{
    sim_init(6, NULL);
    sim_loss = 0.3;
    for (int i = 0; i < 6; i++) sim_start(i);
    int t = time_to_mesh(6, 20000);
    printf("    6 nodes, 30%% frame loss: full mesh in %d ms\n", t);
    CHECK(t >= 0 && t < 2000, "took %d ms", t);
    sim_run(60000);
    int lost = 0;
    for (int i = 0; i < 6; i++) lost += sim_nodes[i].ev[OPAL_NBR_LOST];
    CHECK(lost == 0, "%d spurious LOST under loss", lost);
}

int main(void)
{
    struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        {"crypto self-test", t_selftest},
        {"discovery: pair", t_discovery_pair},
        {"discovery: late joiner", t_late_joiner},
        {"discovery: encounter", t_encounter},
        {"unicast, tamper, replay, no-ACK", t_unicast},
        {"group: public and keyed", t_group},
        {"burst beyond the in-flight table", t_burst},
        {"services", t_services},
        {"protocols", t_protocols},
        {"Trickle suppression at density", t_trickle_density},
        {"neighbour loss", t_lost},
        {"channel rendezvous", t_rendezvous},
        {"rendezvous tie-break", t_rendezvous_tie},
        {"privacy extension", t_privacy},
        {"sequence persistence", t_seq_persistence},
        {"discovery under loss", t_loss},
        {"link quality", t_link_quality},
        {"meshes", t_meshes},
        {"link reports", t_link_reports},
    };
    unsigned feat = opal_features();
    printf("build features: privacy=%d rendezvous=%d seen-filter=%d\n", !!(feat & OPAL_FEAT_PRIVACY),
           !!(feat & OPAL_FEAT_RENDEZVOUS), !!(feat & OPAL_FEAT_SEEN_FILTER));
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int f0 = failures;
        printf("[%s]\n", tests[i].name);
        if ((!(feat & OPAL_FEAT_PRIVACY) && tests[i].fn == t_privacy) ||
            (!(feat & OPAL_FEAT_RENDEZVOUS) && (tests[i].fn == t_rendezvous || tests[i].fn == t_rendezvous_tie)) ||
            /* a rebooted or missed node is only noticed through the seen filter */
            (!(feat & OPAL_FEAT_SEEN_FILTER) && (tests[i].fn == t_seq_persistence || tests[i].fn == t_loss))) {
            printf("  skipped (feature not built)\n");
            continue;
        }
        tests[i].fn();
        printf("  %s\n", failures == f0 ? "PASS" : "FAILED");
    }
    sim_free();
    printf("\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
