#define _POSIX_C_SOURCE 200809L
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

#define ACTIVE_FILE "config.conf"
#define LOCK_FILE ".publisher.lock"
#define VERSION_DIR ".versions"
#define MAX_CONFIG 65536
#define VERSION_PREFIX "v"

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

static void crash_point(const char *point) {
    const char *requested = getenv("ACP_CRASH_AT");
    if (requested && strcmp(requested, point) == 0) {
        fprintf(stderr, "Simulated crash at %s\n", point);
        _exit(99);
    }
}

static int parse_number(const char *s, long min, long max) {
    char *end = NULL;
    long value;
    if (!s || !*s) return 0;
    errno = 0;
    value = strtol(s, &end, 10);
    return errno == 0 && end && *end == '\0' && value >= min && value <= max;
}

static int valid_host(const char *s) {
    size_t i, n = strlen(s);
    if (n == 0 || n > 253) return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':'))
            return 0;
    }
    return 1;
}

static int validate_config(const char *data, size_t len) {
    char *copy, *save = NULL, *line;
    int port = 0, host = 0, connections = 0, timeout = 0;
    if (len == 0 || len > MAX_CONFIG || memchr(data, '\0', len)) return 0;
    copy = malloc(len + 1);
    if (!copy) return 0;
    memcpy(copy, data, len);
    copy[len] = '\0';

    for (line = strtok_r(copy, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char *eq, *key, *value;
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t'))
            line[--n] = '\0';
        while (*line == ' ' || *line == '\t') line++;
        if (*line == '\0' || *line == '#') continue;
        eq = strchr(line, '=');
        if (!eq || strchr(eq + 1, '=')) { free(copy); return 0; }
        *eq = '\0';
        key = line;
        value = eq + 1;
        while (*key && (key[strlen(key)-1] == ' ' || key[strlen(key)-1] == '\t'))
            key[strlen(key)-1] = '\0';
        while (*value == ' ' || *value == '\t') value++;
        if (strcmp(key, "PORT") == 0) {
            if (port || !parse_number(value, 1, 65535)) { free(copy); return 0; }
            port = 1;
        } else if (strcmp(key, "HOST") == 0) {
            if (host || !valid_host(value)) { free(copy); return 0; }
            host = 1;
        } else if (strcmp(key, "MAX_CONNECTIONS") == 0) {
            if (connections || !parse_number(value, 1, 100000)) { free(copy); return 0; }
            connections = 1;
        } else if (strcmp(key, "TIMEOUT") == 0) {
            if (timeout || !parse_number(value, 1, 3600)) { free(copy); return 0; }
            timeout = 1;
        } else {
            free(copy);
            return 0;
        }
    }
    free(copy);
    return port && host && connections && timeout;
}

static int read_regular_file(const char *path, char **out, size_t *out_len) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    char *buf;
    ssize_t got;
    size_t used = 0;
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > MAX_CONFIG) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    buf = malloc(MAX_CONFIG + 1);
    if (!buf) { close(fd); return -1; }
    while ((got = read(fd, buf + used, MAX_CONFIG - used)) > 0) {
        used += (size_t)got;
        if (used == MAX_CONFIG) break;
    }
    if (got < 0) { free(buf); close(fd); return -1; }
    if (close(fd) < 0) { free(buf); return -1; }
    buf[used] = '\0';
    *out = buf;
    *out_len = used;
    return 0;
}

static int write_all(int fd, const char *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static int copy_fd_to_file(int source_fd, int dest_dir_fd, const char *name,
                           mode_t mode) {
    char buf[4096];
    int out = openat(dest_dir_fd, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
    if (out < 0) return -1;
    if (lseek(source_fd, 0, SEEK_SET) < 0) goto fail;
    for (;;) {
        ssize_t n = read(source_fd, buf, sizeof(buf));
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR) continue; goto fail; }
        if (write_all(out, buf, (size_t)n) < 0) goto fail;
    }
    if (fsync(out) < 0) goto fail;
    if (close(out) < 0) return -1;
    return 0;
fail:
    {
        int saved = errno;
        close(out);
        unlinkat(dest_dir_fd, name, 0);
        errno = saved;
        return -1;
    }
}

static int acquire_lock(int rootfd) {
    int fd = openat(rootfd, LOCK_FILE, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    struct flock lock;
    if (fd < 0) return -1;

    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    lock.l_start = 0;
    lock.l_len = 0; /* Lock the entire lock file. */

    /* F_SETLKW waits until competing publishers release their lock. */
    while (fcntl(fd, F_SETLKW, &lock) < 0) {
        if (errno == EINTR) continue;
        {
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
    }
    return fd;
}

static int open_root(const char *path) {
    return open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
}

static void prune_versions(int versionsfd) {
    DIR *dir = fdopendir(dup(versionsfd));
    struct dirent *entry;
    char names[1024][96];
    size_t count = 0, i, j;
    if (!dir) return;
    while ((entry = readdir(dir)) != NULL && count < 1024) {
        struct stat st;
        if (entry->d_name[0] != 'v' || strlen(entry->d_name) >= sizeof(names[0])) continue;
        if (fstatat(versionsfd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode)) {
            strcpy(names[count++], entry->d_name);
        }
    }
    closedir(dir);
    /* Version names contain a sortable timestamp; newest names sort last. */
    for (i = 0; i < count; i++) {
        for (j = i + 1; j < count; j++) {
            if (strcmp(names[i], names[j]) < 0) {
                char tmp[96]; strcpy(tmp, names[i]); strcpy(names[i], names[j]); strcpy(names[j], tmp);
            }
        }
    }
    for (i = 10; i < count; i++) unlinkat(versionsfd, names[i], 0);
    (void)fsync(versionsfd);
}

static int create_version_from_active(int rootfd, int versionsfd, char *name,
                                      size_t name_size) {
    int active = openat(rootfd, ACTIVE_FILE, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    struct timespec ts;
    int out;
    if (active < 0) {
        if (errno == ENOENT) return 1; /* no previous active version */
        return -1;
    }
    if (fstat(active, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(active); errno = EINVAL; return -1;
    }
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) { close(active); return -1; }
    snprintf(name, name_size, VERSION_PREFIX "%lld_%09ld_%ld",
             (long long)ts.tv_sec, ts.tv_nsec, (long)getpid());
    out = copy_fd_to_file(active, versionsfd, name, 0640);
    close(active);
    if (out < 0) return -1;
    if (fsync(versionsfd) < 0) return -1;
    crash_point("after-version-fsync");
    return 0;
}

static int publish_data(int rootfd, int versionsfd, const char *data, size_t len) {
    char temp[96], version[96];
    int fd, lockfd, result;
    struct stat st;
    time_t now = time(NULL);

    lockfd = acquire_lock(rootfd);
    if (lockfd < 0) return -1;

    if (fstatat(rootfd, ACTIVE_FILE, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        !S_ISREG(st.st_mode)) {
        errno = EINVAL; close(lockfd); return -1;
    }
    if (errno != 0 && errno != ENOENT) {
        /* fstatat succeeded above, so errno is irrelevant in that case. */
    }

    snprintf(temp, sizeof(temp), ".config.tmp.%lld.%ld",
             (long long)now, (long)getpid());
    fd = openat(rootfd, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0640);
    if (fd < 0) { close(lockfd); return -1; }
    if (fchmod(fd, 0640) < 0 || write_all(fd, data, len) < 0 || fsync(fd) < 0) {
        int saved = errno;
        close(fd); unlinkat(rootfd, temp, 0); close(lockfd); errno = saved; return -1;
    }
    if (close(fd) < 0) {
        int saved = errno; unlinkat(rootfd, temp, 0); close(lockfd); errno = saved; return -1;
    }
    crash_point("after-temp-fsync");

    result = create_version_from_active(rootfd, versionsfd, version, sizeof(version));
    if (result < 0) {
        int saved = errno; unlinkat(rootfd, temp, 0); close(lockfd); errno = saved; return -1;
    }
    if (renameat(rootfd, temp, rootfd, ACTIVE_FILE) < 0) {
        int saved = errno; unlinkat(rootfd, temp, 0); close(lockfd); errno = saved; return -1;
    }
    crash_point("after-rename");
    if (fsync(rootfd) < 0) { close(lockfd); return -1; }
    prune_versions(versionsfd);
    close(lockfd);
    return 0;
}

static int load_version(int versionsfd, const char *name, char **data, size_t *len) {
    int fd;
    struct stat st;
    char *buf;
    ssize_t n;
    size_t used = 0;
    if (!name || strncmp(name, VERSION_PREFIX, 1) != 0 ||
        strchr(name, '/') || strstr(name, "..") || strlen(name) > 80) {
        errno = EINVAL; return -1;
    }
    fd = openat(versionsfd, name, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        st.st_size > MAX_CONFIG) {
        close(fd); errno = EINVAL; return -1;
    }
    buf = malloc(MAX_CONFIG + 1);
    if (!buf) { close(fd); return -1; }
    while ((n = read(fd, buf + used, MAX_CONFIG - used)) > 0) {
        used += (size_t)n;
        if (used == MAX_CONFIG) break;
    }
    if (n < 0) { free(buf); close(fd); return -1; }
    close(fd);
    buf[used] = '\0';
    *data = buf; *len = used;
    return 0;
}

static void usage(const char *program) {
    fprintf(stderr,
        "Usage:\n"
        "  %s init ROOT\n"
        "  %s publish ROOT CANDIDATE_FILE\n"
        "  %s rollback ROOT VERSION_NAME\n"
        "  %s list ROOT\n", program, program, program, program);
}

int main(int argc, char **argv) {
    int rootfd, versionsfd, rc = EXIT_FAILURE;
    char *data = NULL;
    size_t len = 0;

    if (argc < 3) { usage(argv[0]); return EXIT_FAILURE; }

    if (strcmp(argv[1], "init") == 0 && argc == 3) {
        if (mkdir(argv[2], 0750) < 0 && errno != EEXIST) die("mkdir root");
        rootfd = open_root(argv[2]);
        if (rootfd < 0) die("open root");
        if (mkdirat(rootfd, VERSION_DIR, 0700) < 0 && errno != EEXIST) die("mkdir versions");
        versionsfd = openat(rootfd, VERSION_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (versionsfd < 0) die("open versions");
        close(versionsfd); close(rootfd);
        printf("Initialized configuration store: %s\n", argv[2]);
        return EXIT_SUCCESS;
    }

    if (strcmp(argv[1], "publish") == 0 && argc == 4) {
        if (read_regular_file(argv[3], &data, &len) < 0) die("read candidate");
        if (!validate_config(data, len)) {
            fprintf(stderr, "Validation failed: candidate configuration is invalid.\n");
            free(data); return EXIT_FAILURE;
        }
        rootfd = open_root(argv[2]);
        if (rootfd < 0) die("open root");
        versionsfd = openat(rootfd, VERSION_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (versionsfd < 0) die("open versions");
        if (publish_data(rootfd, versionsfd, data, len) < 0) die("publish");
        printf("Configuration published successfully.\n");
        close(versionsfd); close(rootfd); free(data);
        return EXIT_SUCCESS;
    }

    if (strcmp(argv[1], "rollback") == 0 && argc == 4) {
        rootfd = open_root(argv[2]);
        if (rootfd < 0) die("open root");
        versionsfd = openat(rootfd, VERSION_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (versionsfd < 0) die("open versions");
        if (load_version(versionsfd, argv[3], &data, &len) < 0) die("load version");
        if (!validate_config(data, len)) {
            fprintf(stderr, "Stored version failed validation; refusing rollback.\n");
            free(data); close(versionsfd); close(rootfd); return EXIT_FAILURE;
        }
        if (publish_data(rootfd, versionsfd, data, len) < 0) die("rollback");
        printf("Rollback completed using version %s.\n", argv[3]);
        free(data); close(versionsfd); close(rootfd);
        return EXIT_SUCCESS;
    }

    if (strcmp(argv[1], "list") == 0 && argc == 3) {
        DIR *dir;
        struct dirent *entry;
        rootfd = open_root(argv[2]);
        if (rootfd < 0) die("open root");
        versionsfd = openat(rootfd, VERSION_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (versionsfd < 0) die("open versions");
        dir = fdopendir(dup(versionsfd));
        if (!dir) die("fdopendir");
        while ((entry = readdir(dir)) != NULL) {
            if (entry->d_name[0] == 'v') {
                struct stat st;
                if (fstatat(versionsfd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                    S_ISREG(st.st_mode))
                    puts(entry->d_name);
            }
        }
        closedir(dir); close(versionsfd); close(rootfd);
        return EXIT_SUCCESS;
    }

    usage(argv[0]);
    return rc;
}
