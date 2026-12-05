/* test_ts_recv.c - PI-PORT X390 receiver: byte-exact landing and the
 * partial-final-packet truncation that makes an interrupted stream safe for the
 * existing CMINC follower.
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "test.h"

#include "ts_recv.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int send_all(int fd, const unsigned char *data, size_t length)
{
    size_t done = 0;

    while (done < length) {
        ssize_t wrote = write(fd, data + done, length - done);

        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (wrote == 0) {
            return -1;
        }
        done += (size_t)wrote;
    }
    return 0;
}

static size_t read_file(const char *path, unsigned char *out, size_t capacity)
{
    int fd = open(path, O_RDONLY);
    size_t used = 0;

    if (fd < 0) {
        return (size_t)-1;
    }
    for (;;) {
        ssize_t got = read(fd, out + used, capacity - used);

        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            (void)close(fd);
            return (size_t)-1;
        }
        if (got == 0) {
            break;
        }
        used += (size_t)got;
        if (used == capacity) {
            break;
        }
    }
    (void)close(fd);
    return used;
}

static void remove_tree(const char *directory, const char *id)
{
    char path[512];

    if (id != NULL) {
        (void)snprintf(path, sizeof(path), "%s/%s.ts", directory, id);
        (void)unlink(path);
    }
    (void)rmdir(directory);
}

/* Runs one receiver connection over a socketpair and returns the child status;
 * the parent writes `handshake` then `payload`. */
static int serve_once(const char *directory, const char *handshake,
                      const unsigned char *payload, size_t payload_len)
{
    int sockets[2];
    pid_t child;
    int status = -1;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
        return -1;
    }
    child = fork();
    if (child < 0) {
        (void)close(sockets[0]);
        (void)close(sockets[1]);
        return -1;
    }
    if (child == 0) {
        char error[256] = "";
        int result;

        (void)close(sockets[0]);
        result = ts_recv_serve_fd(sockets[1], directory, error, sizeof(error));
        (void)close(sockets[1]);
        _exit(result == 0 ? 0 : 1);
    }
    (void)close(sockets[1]);
    if (send_all(sockets[0], (const unsigned char *)handshake, strlen(handshake))
            != 0
        || send_all(sockets[0], payload, payload_len) != 0) {
        (void)close(sockets[0]);
        (void)kill(child, SIGKILL);
        (void)waitpid(child, NULL, 0);
        return -1;
    }
    (void)shutdown(sockets[0], SHUT_WR);
    (void)close(sockets[0]);
    if (waitpid(child, &status, 0) != child) {
        return -1;
    }
    return status;
}

static void fill_payload(unsigned char *payload, size_t length)
{
    size_t i;

    for (i = 0; i < length; i++) {
        payload[i] = (unsigned char)(i * 7u + 3u);
    }
}

static void receiver_lands_whole_packets_byte_for_byte(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char path[512];
    unsigned char payload[TS_RECV_PACKET * 10];
    unsigned char landed[sizeof(payload)];
    size_t got;
    int status;

    TEST_BEGIN("receiver_lands_whole_packets_byte_for_byte");
    XIT_CHECK(mkdtemp(directory) != NULL);
    fill_payload(payload, sizeof(payload));
    status = serve_once(directory, "XIT-TS/1 1700000000-0400-0007\n", payload,
                        sizeof(payload));
    XIT_CHECK_INT(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    (void)snprintf(path, sizeof(path), "%s/1700000000-0400-0007.ts", directory);
    got = read_file(path, landed, sizeof(landed));
    XIT_CHECK_INT(got, sizeof(payload));
    XIT_CHECK_MEM(landed, payload, sizeof(payload));
    remove_tree(directory, "1700000000-0400-0007");
}

static void receiver_truncates_a_partial_final_packet(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char path[512];
    unsigned char payload[TS_RECV_PACKET * 10 + 100];
    unsigned char landed[sizeof(payload)];
    size_t got;
    int status;

    TEST_BEGIN("receiver_truncates_a_partial_final_packet");
    XIT_CHECK(mkdtemp(directory) != NULL);
    fill_payload(payload, sizeof(payload));
    status = serve_once(directory, "XIT-TS/1 partial\n", payload, sizeof(payload));
    XIT_CHECK_INT(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    (void)snprintf(path, sizeof(path), "%s/partial.ts", directory);
    got = read_file(path, landed, sizeof(landed));
    XIT_CHECK_INT(got, TS_RECV_PACKET * 10);
    XIT_CHECK_MEM(landed, payload, TS_RECV_PACKET * 10);
    remove_tree(directory, "partial");
}

static void receiver_refuses_an_id_that_could_escape_the_directory(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char escaped[512];
    int status;

    TEST_BEGIN("receiver_refuses_an_id_that_could_escape_the_directory");
    XIT_CHECK(mkdtemp(directory) != NULL);
    status = serve_once(directory, "XIT-TS/1 ../../etc/passwd\n", NULL, 0);
    XIT_CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    (void)snprintf(escaped, sizeof(escaped), "%s/../../etc/passwd.ts", directory);
    XIT_CHECK(access(escaped, F_OK) != 0);
    remove_tree(directory, NULL);
}

static void receiver_refuses_a_short_handshake(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    int status;

    TEST_BEGIN("receiver_refuses_a_short_handshake");
    XIT_CHECK(mkdtemp(directory) != NULL);
    status = serve_once(directory, "XIT-TS/1\n", NULL, 0);
    XIT_CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 0);
    remove_tree(directory, NULL);
}

static void receiver_notifies_loopback_after_partial_truncation(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    int listener;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int notify_port;
    int sockets[2];
    pid_t child;
    unsigned char payload[TS_RECV_PACKET * 3 + 47];
    const char *handshake = "XIT-TS/1 rec-notify-1\n";
    char req[1024];
    size_t req_used = 0;
    int conn;
    int status = -1;

    TEST_BEGIN("receiver_notifies_loopback_after_partial_truncation");
    XIT_CHECK(mkdtemp(directory) != NULL);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    XIT_CHECK(listener >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    XIT_CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    XIT_CHECK(listen(listener, 1) == 0);
    XIT_CHECK(getsockname(listener, (struct sockaddr *)&addr, &alen) == 0);
    notify_port = (int)ntohs(addr.sin_port);

    XIT_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    child = fork();
    XIT_CHECK(child >= 0);
    if (child == 0) {
        char error[256] = "";
        int r;
        (void)close(listener);
        (void)close(sockets[0]);
        r = ts_recv_serve_fd_notify(sockets[1], directory, notify_port, error,
                                    sizeof(error));
        (void)close(sockets[1]);
        _exit(r == 0 ? 0 : 1);
    }
    (void)close(sockets[1]);
    fill_payload(payload, sizeof(payload));
    XIT_CHECK(send_all(sockets[0], (const unsigned char *)handshake,
                       strlen(handshake)) == 0);
    XIT_CHECK(send_all(sockets[0], payload, sizeof(payload)) == 0);
    (void)shutdown(sockets[0], SHUT_WR);
    (void)close(sockets[0]);

    conn = accept(listener, NULL, NULL);
    XIT_CHECK(conn >= 0);
    for (;;) {
        ssize_t got = read(conn, req + req_used, sizeof(req) - 1 - req_used);
        if (got <= 0) {
            break;
        }
        req_used += (size_t)got;
        if (strstr(req, "\"ts_bytes\":") != NULL && strchr(req, '}') != NULL) {
            break;
        }
    }
    req[req_used] = '\0';
    (void)send_all(conn, (const unsigned char *)"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", 40);
    (void)close(conn);
    (void)close(listener);
    XIT_CHECK(waitpid(child, &status, 0) == child);
    XIT_CHECK_INT(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    XIT_CHECK(strstr(req, "POST /api/recordings/push/finish ") != NULL);
    XIT_CHECK(strstr(req, "\"id\":\"rec-notify-1\"") != NULL);
    XIT_CHECK(strstr(req, "\"ok\":true") != NULL);
    XIT_CHECK(strstr(req, "\"ts_bytes\":564") != NULL);
    remove_tree(directory, "rec-notify-1");
}

static int pick_free_port(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int port = -1;

    if (s < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0
        && getsockname(s, (struct sockaddr *)&addr, &len) == 0) {
        port = (int)ntohs(addr.sin_port);
    }
    (void)close(s);
    return port;
}

static int connect_loopback_retry(int port)
{
    struct sockaddr_in addr;
    int attempt;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    for (attempt = 0; attempt < 50; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return -1;
        }
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        (void)close(fd);
        usleep(20000);
    }
    return -1;
}

static pid_t spawn_listener(int port, const char *directory,
                            const ts_recv_options *opts)
{
    pid_t child = fork();

    if (child == 0) {
        char address[64];
        char error[256] = "";
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDERR_FILENO);
            (void)close(devnull);
        }
        (void)snprintf(address, sizeof(address), "127.0.0.1:%d", port);
        (void)ts_recv_listen_opts(address, directory, 0, opts, error,
                                  sizeof(error));
        _exit(1);
    }
    return child;
}

static void stop_listener(pid_t child)
{
    if (child > 0) {
        (void)kill(child, SIGTERM);
        (void)waitpid(child, NULL, 0);
    }
}

static void listener_survives_garbage_handshake_and_lands_next(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char path[512];
    unsigned char payload[TS_RECV_PACKET * 4];
    unsigned char landed[sizeof(payload)];
    ts_recv_options opts = { 0, 500, 1000 };
    int port = pick_free_port();
    pid_t child;
    int fd1, fd2;
    size_t got;

    TEST_BEGIN("listener_survives_garbage_handshake_and_lands_next");
    XIT_CHECK(mkdtemp(directory) != NULL);
    XIT_CHECK(port > 0);
    child = spawn_listener(port, directory, &opts);
    XIT_CHECK(child > 0);

    fd1 = connect_loopback_retry(port);
    XIT_CHECK(fd1 >= 0);
    XIT_CHECK(send_all(fd1, (const unsigned char *)"GARBAGE-PROTO\n", 14) == 0);
    (void)close(fd1);

    fill_payload(payload, sizeof(payload));
    fd2 = connect_loopback_retry(port);
    XIT_CHECK(fd2 >= 0);
    XIT_CHECK(send_all(fd2, (const unsigned char *)"XIT-TS/1 after-garbage\n", 23) == 0);
    XIT_CHECK(send_all(fd2, payload, sizeof(payload)) == 0);
    (void)shutdown(fd2, SHUT_WR);
    (void)close(fd2);

    (void)snprintf(path, sizeof(path), "%s/after-garbage.ts", directory);
    for (int i = 0; i < 50; i++) {
        struct stat st;
        if (stat(path, &st) == 0 && (size_t)st.st_size == sizeof(payload)) {
            break;
        }
        usleep(20000);
    }
    stop_listener(child);
    got = read_file(path, landed, sizeof(landed));
    XIT_CHECK_INT(got, sizeof(payload));
    XIT_CHECK_MEM(landed, payload, sizeof(payload));
    remove_tree(directory, "after-garbage");
}

static void listener_survives_duplicate_id_and_lands_next(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char dup_path[512];
    char ok_path[512];
    unsigned char payload[TS_RECV_PACKET * 3];
    unsigned char landed[sizeof(payload)];
    ts_recv_options opts = { 0, 500, 1000 };
    int port = pick_free_port();
    pid_t child;
    int pre_fd, fd1, fd2;
    size_t got;

    TEST_BEGIN("listener_survives_duplicate_id_and_lands_next");
    XIT_CHECK(mkdtemp(directory) != NULL);
    XIT_CHECK(port > 0);
    (void)snprintf(dup_path, sizeof(dup_path), "%s/dup-id.ts", directory);
    pre_fd = open(dup_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    XIT_CHECK(pre_fd >= 0);
    (void)close(pre_fd);

    child = spawn_listener(port, directory, &opts);
    XIT_CHECK(child > 0);

    fd1 = connect_loopback_retry(port);
    XIT_CHECK(fd1 >= 0);
    XIT_CHECK(send_all(fd1, (const unsigned char *)"XIT-TS/1 dup-id\n", 16) == 0);
    (void)close(fd1);

    fill_payload(payload, sizeof(payload));
    fd2 = connect_loopback_retry(port);
    XIT_CHECK(fd2 >= 0);
    XIT_CHECK(send_all(fd2, (const unsigned char *)"XIT-TS/1 fresh-id\n", 18) == 0);
    XIT_CHECK(send_all(fd2, payload, sizeof(payload)) == 0);
    (void)shutdown(fd2, SHUT_WR);
    (void)close(fd2);

    (void)snprintf(ok_path, sizeof(ok_path), "%s/fresh-id.ts", directory);
    for (int i = 0; i < 50; i++) {
        struct stat st;
        if (stat(ok_path, &st) == 0 && (size_t)st.st_size == sizeof(payload)) {
            break;
        }
        usleep(20000);
    }
    stop_listener(child);
    got = read_file(ok_path, landed, sizeof(landed));
    XIT_CHECK_INT(got, sizeof(payload));
    XIT_CHECK_MEM(landed, payload, sizeof(payload));
    (void)unlink(dup_path);
    remove_tree(directory, "fresh-id");
}

static void listener_closes_silent_peer_after_handshake_timeout(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char path[512];
    unsigned char payload[TS_RECV_PACKET * 2];
    unsigned char landed[sizeof(payload)];
    ts_recv_options opts = { 0, 250, 1000 };
    int port = pick_free_port();
    pid_t child;
    int fd1, fd2;
    char probe;
    ssize_t r;
    size_t got;

    TEST_BEGIN("listener_closes_silent_peer_after_handshake_timeout");
    XIT_CHECK(mkdtemp(directory) != NULL);
    XIT_CHECK(port > 0);
    child = spawn_listener(port, directory, &opts);
    XIT_CHECK(child > 0);

    fd1 = connect_loopback_retry(port);
    XIT_CHECK(fd1 >= 0);
    /* Silent peer sends nothing; listener must close it after ~250ms. */
    r = read(fd1, &probe, 1);
    XIT_CHECK(r == 0);
    (void)close(fd1);

    fill_payload(payload, sizeof(payload));
    fd2 = connect_loopback_retry(port);
    XIT_CHECK(fd2 >= 0);
    XIT_CHECK(send_all(fd2, (const unsigned char *)"XIT-TS/1 after-silent\n", 22) == 0);
    XIT_CHECK(send_all(fd2, payload, sizeof(payload)) == 0);
    (void)shutdown(fd2, SHUT_WR);
    (void)close(fd2);

    (void)snprintf(path, sizeof(path), "%s/after-silent.ts", directory);
    for (int i = 0; i < 50; i++) {
        struct stat st;
        if (stat(path, &st) == 0 && (size_t)st.st_size == sizeof(payload)) {
            break;
        }
        usleep(20000);
    }
    stop_listener(child);
    got = read_file(path, landed, sizeof(landed));
    XIT_CHECK_INT(got, sizeof(payload));
    XIT_CHECK_MEM(landed, payload, sizeof(payload));
    remove_tree(directory, "after-silent");
}

static void idle_timeout_finalizes_whole_packets_and_notifies_ok(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char path[512];
    int listener;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    int notify_port;
    int sockets[2];
    pid_t child;
    unsigned char payload[TS_RECV_PACKET * 2 + 55];
    unsigned char landed[sizeof(payload)];
    const char *handshake = "XIT-TS/1 idle-1\n";
    char req[1024];
    size_t req_used = 0;
    int conn;
    int status = -1;
    size_t got;

    TEST_BEGIN("idle_timeout_finalizes_whole_packets_and_notifies_ok");
    XIT_CHECK(mkdtemp(directory) != NULL);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    XIT_CHECK(listener >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    XIT_CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    XIT_CHECK(listen(listener, 1) == 0);
    XIT_CHECK(getsockname(listener, (struct sockaddr *)&addr, &alen) == 0);
    notify_port = (int)ntohs(addr.sin_port);

    XIT_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    child = fork();
    XIT_CHECK(child >= 0);
    if (child == 0) {
        char error[256] = "";
        ts_recv_options opts;
        int r;
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDERR_FILENO);
            (void)close(devnull);
        }
        opts.notify_port = notify_port;
        opts.handshake_timeout_ms = 500;
        opts.idle_timeout_ms = 250;
        (void)close(listener);
        (void)close(sockets[0]);
        r = ts_recv_serve_fd_opts(sockets[1], directory, &opts, error,
                                  sizeof(error));
        (void)close(sockets[1]);
        _exit(r == 0 ? 0 : 1);
    }
    (void)close(sockets[1]);
    fill_payload(payload, sizeof(payload));
    XIT_CHECK(send_all(sockets[0], (const unsigned char *)handshake,
                       strlen(handshake)) == 0);
    XIT_CHECK(send_all(sockets[0], payload, sizeof(payload)) == 0);
    /* Keep sockets[0] open without sending more bytes: idle timeout must fire. */
    conn = accept(listener, NULL, NULL);
    XIT_CHECK(conn >= 0);
    for (;;) {
        ssize_t n = read(conn, req + req_used, sizeof(req) - 1 - req_used);
        if (n <= 0) {
            break;
        }
        req_used += (size_t)n;
        if (strstr(req, "\"ts_bytes\":") != NULL && strchr(req, '}') != NULL) {
            break;
        }
    }
    req[req_used] = '\0';
    (void)send_all(conn, (const unsigned char *)"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", 40);
    (void)close(conn);
    (void)close(listener);
    (void)close(sockets[0]);
    XIT_CHECK(waitpid(child, &status, 0) == child);
    XIT_CHECK_INT(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    XIT_CHECK(strstr(req, "\"id\":\"idle-1\"") != NULL);
    XIT_CHECK(strstr(req, "\"ok\":true") != NULL);
    XIT_CHECK(strstr(req, "\"ts_bytes\":376") != NULL);
    (void)snprintf(path, sizeof(path), "%s/idle-1.ts", directory);
    got = read_file(path, landed, sizeof(landed));
    XIT_CHECK_INT(got, TS_RECV_PACKET * 2);
    remove_tree(directory, "idle-1");
}

static void writer_lock_held_during_receive_and_released_on_eof(void)
{
    char directory[] = "/tmp/xit-ts-recv-XXXXXX";
    char path[512];
    int sockets[2];
    pid_t child;
    unsigned char payload[TS_RECV_PACKET];
    int probe_fd = -1;
    int status = -1;

    TEST_BEGIN("writer_lock_held_during_receive_and_released_on_eof");
    XIT_CHECK(mkdtemp(directory) != NULL);
    XIT_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    child = fork();
    XIT_CHECK(child >= 0);
    if (child == 0) {
        char error[256] = "";
        int r;
        (void)close(sockets[0]);
        r = ts_recv_serve_fd(sockets[1], directory, error, sizeof(error));
        (void)close(sockets[1]);
        _exit(r == 0 ? 0 : 1);
    }
    (void)close(sockets[1]);
    fill_payload(payload, sizeof(payload));
    XIT_CHECK(send_all(sockets[0], (const unsigned char *)"XIT-TS/1 lock-1\n", 16) == 0);
    XIT_CHECK(send_all(sockets[0], payload, sizeof(payload)) == 0);

    (void)snprintf(path, sizeof(path), "%s/lock-1.ts", directory);
    for (int i = 0; i < 50; i++) {
        struct stat st;
        if (stat(path, &st) == 0 && st.st_size >= (off_t)TS_RECV_PACKET) {
            break;
        }
        usleep(20000);
    }
    probe_fd = open(path, O_RDONLY);
    XIT_CHECK(probe_fd >= 0);
    XIT_CHECK(flock(probe_fd, LOCK_SH | LOCK_NB) != 0);
    XIT_CHECK_INT(errno, EWOULDBLOCK);

    (void)shutdown(sockets[0], SHUT_WR);
    (void)close(sockets[0]);
    XIT_CHECK(waitpid(child, &status, 0) == child);
    XIT_CHECK_INT(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);

    XIT_CHECK(flock(probe_fd, LOCK_SH | LOCK_NB) == 0);
    (void)flock(probe_fd, LOCK_UN);
    (void)close(probe_fd);
    remove_tree(directory, "lock-1");
}

static void missing_directory_created_at_startup_and_lands(void)
{
    char parent[] = "/tmp/xit-ts-recv-parent-XXXXXX";
    char directory[512];
    char path[600];
    unsigned char payload[TS_RECV_PACKET * 2];
    unsigned char landed[sizeof(payload)];
    ts_recv_options opts = { 0, 500, 1000 };
    int port = pick_free_port();
    pid_t child;
    int fd;
    size_t got;

    TEST_BEGIN("missing_directory_created_at_startup_and_lands");
    XIT_CHECK(mkdtemp(parent) != NULL);
    (void)snprintf(directory, sizeof(directory), "%s/nested", parent);
    XIT_CHECK(access(directory, F_OK) != 0);
    XIT_CHECK(port > 0);
    child = spawn_listener(port, directory, &opts);
    XIT_CHECK(child > 0);

    fill_payload(payload, sizeof(payload));
    fd = connect_loopback_retry(port);
    XIT_CHECK(fd >= 0);
    XIT_CHECK(send_all(fd, (const unsigned char *)"XIT-TS/1 mkdir-1\n", 17) == 0);
    XIT_CHECK(send_all(fd, payload, sizeof(payload)) == 0);
    (void)shutdown(fd, SHUT_WR);
    (void)close(fd);

    (void)snprintf(path, sizeof(path), "%s/mkdir-1.ts", directory);
    for (int i = 0; i < 50; i++) {
        struct stat st;
        if (stat(path, &st) == 0 && (size_t)st.st_size == sizeof(payload)) {
            break;
        }
        usleep(20000);
    }
    stop_listener(child);
    got = read_file(path, landed, sizeof(landed));
    XIT_CHECK_INT(got, sizeof(payload));
    XIT_CHECK_MEM(landed, payload, sizeof(payload));
    remove_tree(directory, "mkdir-1");
    (void)rmdir(parent);
}

TEST_MAIN_BEGIN()
    RUN(receiver_lands_whole_packets_byte_for_byte);
    RUN(receiver_truncates_a_partial_final_packet);
    RUN(receiver_refuses_an_id_that_could_escape_the_directory);
    RUN(receiver_refuses_a_short_handshake);
    RUN(receiver_notifies_loopback_after_partial_truncation);
    RUN(listener_survives_garbage_handshake_and_lands_next);
    RUN(listener_survives_duplicate_id_and_lands_next);
    RUN(listener_closes_silent_peer_after_handshake_timeout);
    RUN(idle_timeout_finalizes_whole_packets_and_notifies_ok);
    RUN(writer_lock_held_during_receive_and_released_on_eof);
    RUN(missing_directory_created_at_startup_and_lands);
TEST_MAIN_END()
