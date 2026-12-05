// The ESP32 node logic built for Linux, with the fake CDC device, for
// testing against a real Go usb-bridge node without hardware.
//
//   ubnode_host --dir DIR --name NAME pair HOST[:PORT] CODE
//   ubnode_host --dir DIR --name NAME run [--seconds N] [--listen PORT [--code]]
//     (--code prints a pairing code for "usbbridge pair HOST:PORT CODE")
//   ubnode_host --dir DIR --name NAME fp | peers | unpair NAME
//   ubnode_host --dir DIR --name NAME access KEY all|NAME...
//   ubnode_host --dir DIR --name NAME serial KEY off|"115200 8N1"
//
// DIR holds the node key and the paired peer, one file per key (what the
// ESP keeps in NVS).
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ub_fake_cdc.h"
#include "ub_log.h"
#include "ub_node.h"

static const char *dir = ".";

static void path_for(const char *key, char *out, size_t cap) { snprintf(out, cap, "%s/%s", dir, key); }

static int file_get(void *ctx, const char *key, uint8_t *buf, size_t cap, size_t *len)
{
    (void)ctx;
    char p[512];
    path_for(key, p, sizeof(p));
    FILE *f = fopen(p, "rb");
    if (!f) {
        return -1;
    }
    size_t n = fread(buf, 1, cap, f);
    int more = fgetc(f) != EOF;
    fclose(f);
    if (more) {
        return -1;
    }
    *len = n;
    return 0;
}

static int file_set(void *ctx, const char *key, const uint8_t *buf, size_t len)
{
    (void)ctx;
    char p[512], tmp[520];
    path_for(key, p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    mode_t old = umask(077);
    FILE *f = fopen(tmp, "wb");
    umask(old);
    if (!f) {
        return -1;
    }
    int ok = fwrite(buf, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    return ok && rename(tmp, p) == 0 ? 0 : -1;
}

static int file_erase(void *ctx, const char *key)
{
    (void)ctx;
    char p[512];
    path_for(key, p, sizeof(p));
    return unlink(p) == 0 || errno == ENOENT ? 0 : -1;
}

static volatile sig_atomic_t stop, toggle_plug, toggle_plug2;
static void on_signal(int sig)
{
    if (sig == SIGUSR1) {
        toggle_plug = 1; // simulate unplugging or plugging the device
    } else if (sig == SIGUSR2) {
        toggle_plug2 = 1; // the same for the second fake device
    } else {
        stop = 1;
    }
}

static int usage(void)
{
    fprintf(stderr, "usage: ubnode_host [--dir DIR] [--name NAME] [--fakes N] [--debug] pair HOST[:PORT] CODE |\n"
                    "       run [--seconds N] [--listen PORT [--code]] | fp | peers | unpair NAME |\n"
                    "       access KEY all|NAME... | serial KEY off|\"115200 8N1\"\n");
    return 2;
}

int main(int argc, char **argv)
{
    const char *name = "espfake";
    int nfakes = 1;
    int i = 1;
    for (; i < argc; i++) {
        if (strcmp(argv[i], "--fakes") == 0 && i + 1 < argc) {
            nfakes = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) {
            dir = argv[++i];
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--debug") == 0) {
            ub_log_set_level(UB_LOG_DEBUG);
        } else {
            break;
        }
    }
    if (i >= argc) {
        return usage();
    }
    signal(SIGPIPE, SIG_IGN);
    mkdir(dir, 0700);
    ub_store_t store = {file_get, file_set, file_erase, NULL};
    ub_backend_t *fake = ub_fake_cdc_new_n(nfakes);
    if (fake == NULL) {
        return usage();
    }
    static ub_node_t node;
    if (ub_node_init(&node, name, store, fake) != 0) {
        return 1;
    }
    const char *cmd = argv[i];
    if (strcmp(cmd, "fp") == 0) {
        printf("%s\n", node.id.fp);
        return 0;
    }
    if (strcmp(cmd, "pair") == 0) {
        if (i + 2 >= argc) {
            return usage();
        }
        char err[256], pname[UB_NAME_MAX + 1];
        if (ub_node_pair(&node, argv[i + 1], argv[i + 2], 1, err, sizeof(err), pname) != 0) {
            fprintf(stderr, "pairing failed: %s\n", err);
            return 1;
        }
        printf("paired with %s\n", pname);
        return 0;
    }
    if (strcmp(cmd, "peers") == 0) {
        static ub_node_status_t st;
        ub_node_status(&node, &st);
        for (int k = 0; k < st.npeers; k++) {
            printf("%s %s %s:%d reverse=%d\n", st.peers[k].p.name, st.peers[k].p.fp, st.peers[k].p.host,
                   st.peers[k].p.port, st.peers[k].p.reverse);
        }
        return 0;
    }
    if (strcmp(cmd, "unpair") == 0) {
        return i + 1 < argc && ub_node_unpair(&node, argv[i + 1]) == 0 ? 0 : 1;
    }
    if (strcmp(cmd, "access") == 0) {
        // access KEY all | access KEY NAME...
        if (i + 2 >= argc) {
            return usage();
        }
        char err[160];
        int all = strcmp(argv[i + 2], "all") == 0;
        if (ub_node_set_access(&node, argv[i + 1], all, (const char *const *)&argv[i + 2], all ? 0 : argc - i - 2,
                               err, sizeof(err)) != 0) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        return 0;
    }
    if (strcmp(cmd, "serial") == 0) {
        // serial KEY off | serial KEY "115200 8N1"
        if (i + 2 >= argc) {
            return usage();
        }
        char err[160];
        ub_line_t l;
        int on = strcmp(argv[i + 2], "off") != 0;
        if (on && ub_line_parse(argv[i + 2], &l) != 0) {
            fprintf(stderr, "bad line settings %s\n", argv[i + 2]);
            return 1;
        }
        if (ub_node_set_serial(&node, argv[i + 1], on, on ? &l : NULL, err, sizeof(err)) != 0) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        return 0;
    }
    if (strcmp(cmd, "run") == 0) {
        int seconds = 0, port = 0, code = 0;
        for (int j = i + 1; j < argc; j++) {
            if (strcmp(argv[j], "--seconds") == 0 && j + 1 < argc) {
                seconds = atoi(argv[++j]);
            } else if (strcmp(argv[j], "--listen") == 0 && j + 1 < argc) {
                port = atoi(argv[++j]);
            } else if (strcmp(argv[j], "--code") == 0) {
                code = 1;
            } else {
                return usage();
            }
        }
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        signal(SIGUSR1, on_signal);
        signal(SIGUSR2, on_signal);
        if (ub_node_start(&node) != 0) {
            return 1;
        }
        if (port && ub_node_listen(&node, port) != 0) {
            return 1;
        }
        if (code) {
            char c[UB_CODE_DISPLAY];
            int valid;
            if (ub_node_pair_code(&node, c, &valid) != 0) {
                return 1;
            }
            printf("Pairing code: %s (valid %d s)\n", c, valid);
            fflush(stdout);
        }
        UB_LOGI("running with %d peers (SIGUSR1 unplugs or plugs the fake device)", node.npeers);
        int present = 1, present2 = 1;
        for (int t = 0; !stop && (seconds == 0 || t < seconds); t++) {
            sleep(1);
            ub_node_tick(&node);
            if (toggle_plug) {
                toggle_plug = 0;
                present = !present;
                ub_fake_cdc_set_present(fake, present);
                UB_LOGI("fake device 1-1 %s", present ? "plugged in" : "unplugged");
            }
            if (toggle_plug2 && nfakes > 1) {
                toggle_plug2 = 0;
                present2 = !present2;
                ub_fake_cdc_set_present_i(fake, 1, present2);
                UB_LOGI("fake device 1-2 %s", present2 ? "plugged in" : "unplugged");
            }
            if (t % 10 == 9) {
                static ub_node_status_t st;
                ub_node_status(&node, &st);
                UB_LOGI("status: %d peers, idle %d, serving %d, %d sessions", st.npeers, st.idle, st.serving,
                        st.session_active);
            }
        }
        ub_node_stop(&node);
        sleep(1);
        UB_LOGI("stopped");
        return 0;
    }
    return usage();
}
