/*
 * OPAL simulator benchmarks. Writes raw CSV files (one row per sample) into the directory given
 * as the first argument. The simulator has an ideal MAC: frames take 1 ms, there are no
 * collisions and no CSMA backoff; loss is independent per receiver and per frame.
 *
 *   bench_opal OUTDIR [variant-label]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"

static const char *outdir, *variant;

static FILE *csv(const char *name, const char *header)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", outdir, name);
    FILE *f = fopen(p, "w");
    if (!f) {
        perror(p);
        exit(1);
    }
    fprintf(f, "%s\n", header);
    return f;
}

static int time_to_mesh(int n, int limit)
{
    for (int t = 0; t <= limit; t++) {
        bool all = true;
        for (int i = 0; i < n && all; i++)
            for (int j = 0; j < n && all; j++)
                if (i != j && !sim_knows(i, j)) all = false;
        if (all) return t;
        sim_run(1);
    }
    return -1;
}

/* Two settled nodes come into range: time until both know each other. */
static void b_encounter(void)
{
    FILE *f = csv("sim_encounter.csv", "imax_ms,run,latency_ms");
    const uint32_t imax[] = {250, 500, 1000, 2000};
    for (int v = 0; v < 4; v++) {
        opal_config_t cfg;
        opal_default_config(&cfg);
        cfg.imax_ms = imax[v];
        sim_seed = 100 + v;
        sim_init(2, &cfg);
        sim_link(0, 1, false);
        sim_start(0);
        sim_start(1);
        sim_run(20 * imax[v]);
        for (int r = 0; r < 300; r++) {
            sim_link(0, 1, true);
            int t = time_to_mesh(2, 20 * imax[v]);
            fprintf(f, "%u,%d,%d\n", imax[v], r, t);
            sim_run(200);
            sim_link(0, 1, false);
            sim_run(12 * imax[v] + 1000 + (r * 37) % 1000); /* apart long enough to forget each other */
        }
    }
    fclose(f);
}

/* A newcomer powers on next to a settled group of N: time until everyone knows everyone. */
static void b_join(void)
{
    FILE *f = csv("sim_join.csv", "group_size,run,latency_ms");
    const int sizes[] = {1, 2, 4, 8, 12, 16, 23};
    for (int v = 0; v < 7; v++)
        for (int r = 0; r < 30; r++) {
            int n = sizes[v];
            sim_seed = 1000 + v * 100 + r;
            sim_init(n + 1, NULL);
            for (int i = 0; i < n; i++) sim_start(i);
            sim_run(15000 + r * 13);
            sim_start(n);
            fprintf(f, "%d,%d,%d\n", n, r, time_to_mesh(n + 1, 10000));
        }
    fclose(f);
}

/* Steady-state beacon load as a function of density, with and without suppression. */
static void b_density(void)
{
    FILE *f = csv("sim_density.csv", "nodes,k,run,beacons_per_node_s,airtime_pct,spurious_lost");
    const int sizes[] = {2, 4, 8, 12, 16, 24};
    const int ks[] = {0, 2};
    for (int v = 0; v < 6; v++)
        for (int kk = 0; kk < 2; kk++)
            for (int r = 0; r < 3; r++) {
                opal_config_t cfg;
                opal_default_config(&cfg);
                cfg.k = (uint8_t)ks[kk];
                int n = sizes[v];
                sim_seed = 5000 + v * 10 + kk * 3 + r;
                sim_init(n, &cfg);
                for (int i = 0; i < n; i++) sim_start(i);
                sim_run(20000);
                uint64_t b0 = 0, a0 = 0;
                for (int i = 0; i < n; i++) {
                    b0 += sim_nodes[i].tx_beacons;
                    a0 += sim_nodes[i].tx_airtime_us;
                }
                const uint32_t T = 60000;
                sim_run(T);
                uint64_t b = 0, a = 0;
                int lost = 0;
                for (int i = 0; i < n; i++) {
                    b += sim_nodes[i].tx_beacons;
                    a += sim_nodes[i].tx_airtime_us;
                    lost += sim_nodes[i].ev[OPAL_NBR_LOST];
                }
                fprintf(f, "%d,%d,%d,%.4f,%.5f,%d\n", n, ks[kk], r, (double)(b - b0) / n / (T / 1000.0),
                        100.0 * (double)(a - a0) / (T * 1000.0), lost);
            }
    fclose(f);
}

/* Six nodes power on together under independent frame loss: time to a full mesh, and spurious
 * LOST events over the following minute. */
static void b_loss(void)
{
    char name[64];
    snprintf(name, sizeof name, "sim_loss_%s.csv", variant);
    FILE *f = csv(name, "variant,loss_pct,run,mesh_ms,spurious_lost_per_min");
    const int loss[] = {0, 10, 20, 30, 40, 50};
    for (int v = 0; v < 6; v++)
        for (int r = 0; r < 200; r++) {
            sim_seed = 9000 + v * 1000 + r;
            sim_init(6, NULL);
            sim_loss = loss[v] / 100.0;
            for (int i = 0; i < 6; i++) sim_start(i);
            int t = time_to_mesh(6, 30000);
            sim_run(60000);
            int lost = 0;
            for (int i = 0; i < 6; i++) lost += sim_nodes[i].ev[OPAL_NBR_LOST];
            fprintf(f, "%s,%d,%d,%d,%d\n", variant, loss[v], r, t, lost);
        }
    fclose(f);
}

/* Time to declare a neighbour lost: silent (timeout) and with unicast traffic (unacked frames). */
static void b_lost(void)
{
    FILE *f = csv("sim_lost.csv", "mode,run,latency_ms");
    for (int r = 0; r < 20; r++) {
        sim_seed = 7000 + r;
        sim_init(2, NULL);
        sim_start(0);
        sim_start(1);
        sim_run(5000 + r * 71);
        sim_link(0, 1, false);
        uint32_t t0 = sim_now;
        while (!sim_nodes[0].ev[OPAL_NBR_LOST] && sim_now - t0 < 60000) sim_run(1);
        fprintf(f, "silent,%d,%u\n", r, sim_now - t0);
        sim_link(0, 1, true);
        sim_run(3000);
        sim_link(0, 1, false);
        t0 = sim_now;
        opal_addr_t d;
        memcpy(d.b, sim_nodes[1].addr, 6);
        while (sim_nodes[0].ev[OPAL_NBR_LOST] < 2 && sim_now - t0 < 60000) {
            opal_send(sim_nodes[0].o, &d, OPAL_PROTO_LOCAL1, (const uint8_t *)"x", 1, NULL);
            sim_run(5);
        }
        fprintf(f, "traffic,%d,%u\n", r, sim_now - t0);
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s OUTDIR [variant]\n", argv[0]);
        return 2;
    }
    outdir = argv[1];
    variant = argc > 2 ? argv[2] : "default";
    b_loss();
    if (strcmp(variant, "default") != 0) return 0; /* variants only rerun the loss benchmark */
    b_encounter();
    b_join();
    b_density();
    b_lost();
    sim_free();
    return 0;
}
