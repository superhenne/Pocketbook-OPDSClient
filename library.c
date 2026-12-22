// Tells the PocketBook firmware about new books.
//
// BookReady() alone does not index a new file on most firmware versions, so we
// also run the firmware's own scanner.app. The scanner keeps running after it
// is done, so somebody has to wait for its "Scan finished" line and stop it.
// A detached helper process does that: the app stays usable, and the scan
// completes even if the app is closed right after the download.
#define _GNU_SOURCE
#include "opds_app.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SCANNER_PATH
#define SCANNER_PATH "/ebrmain/bin/scanner.app"
#define SCANNER_PATH_OLD "/ebrmain/cramfs/bin/scanner.app"
#define SCAN_DELAY_SEC 2      // Groups books that are downloaded in quick succession
#endif
#define SCAN_TIMEOUT_SEC 300
#define SCAN_ARG "--scan-library"
#define SCAN_LOCK "/tmp/opds_client_scan.lock"
#define SCAN_REQUEST "/tmp/opds_client_scan.request"
#define SCAN_OUTPUT "/tmp/opds_client_scan.out"

extern char **environ;
extern void LogDebug(const char *msg);

static int ScanFinished() {
    FILE *f = fopen(SCAN_OUTPUT, "r");
    if (!f) return 0;
    char line[1024];
    int found = 0;
    while (!found && fgets(line, sizeof(line), f)) found = strstr(line, "Scan finished") != NULL;
    fclose(f);
    return found;
}

static void RunScanner() {
    const char *scanner = SCANNER_PATH;
#ifdef SCANNER_PATH_OLD
    if (access(scanner, X_OK) != 0) scanner = SCANNER_PATH_OLD;
#endif

    unlink(SCAN_OUTPUT);
    pid_t pid = fork();
    if (pid < 0) { LogDebug("Library scan: fork failed."); return; }
    if (pid == 0) {
        int out = open(SCAN_OUTPUT, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out >= 0) { dup2(out, STDOUT_FILENO); dup2(out, STDERR_FILENO); }
        execl(scanner, scanner, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    for (int i = 0; i < SCAN_TIMEOUT_SEC * 5; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            char msg[128];
            snprintf(msg, sizeof(msg), "Library scan: scanner exited by itself, status %d, finished=%d.", status, ScanFinished());
            LogDebug(msg);
            return;
        }
        if (ScanFinished()) {
            LogDebug("Library scan: finished.");
            break;
        }
        usleep(200000);
    }
    if (!ScanFinished()) LogDebug("Library scan: timed out.");

    // Only ever stops the scanner started above
    kill(pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) return;
        usleep(100000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

// Entry point of the helper process. Returns 0 if this is a normal app start.
int HandleScanArgument(int argc, char *argv[]) {
    if (argc < 2 || strcmp(argv[1], SCAN_ARG) != 0) return 0;

    // Detach, so that the app does not have to wait and may exit
    if (fork() != 0) return 1;
    setsid();
    signal(SIGCHLD, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    for (int fd = 3; fd < 1024; fd++) close(fd);

    int lock = open(SCAN_LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0) return 1;

    // Only one scan at a time. If another helper holds the lock, it picks up our
    // request file after its current scan, so a book is never missed.
    while (access(SCAN_REQUEST, F_OK) == 0 && flock(lock, LOCK_EX | LOCK_NB) == 0) {
        sleep(SCAN_DELAY_SEC);
        if (unlink(SCAN_REQUEST) != 0) break;
        RunScanner();
        flock(lock, LOCK_UN);
    }
    close(lock);
    return 1;
}

void AddBookToLibrary(const char *path) {
    BookPreparing(path);
    BookReady(path);

    int fd = open(SCAN_REQUEST, O_WRONLY | O_CREAT, 0600);
    if (fd < 0) { LogDebug("Library scan: could not create request."); return; }
    close(fd);

    // Start our own binary again instead of plain fork(): InkView has threads
    char *args[] = {"OPDSClient.app", SCAN_ARG, NULL};
    pid_t pid;
    int rc = posix_spawn(&pid, "/proc/self/exe", NULL, NULL, args, environ);
    if (rc != 0) { LogDebug("Library scan: could not start helper."); return; }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}
