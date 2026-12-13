/* Main executable of "TDongle BLE Test.app" (built by tools/make_ble_app.sh).
 *
 * macOS attributes Bluetooth access to the *responsible* process and kills it when that app's Info.plist lacks
 * NSBluetoothAlwaysUsageDescription. A CLI started from this session is attributed to its host app, so the
 * Bluetooth regression runs as a child of this tiny bundle instead: launched by `open`, the bundle is responsible,
 * its Info.plist declares the usage, and the child Python inherits the grant.
 *
 * Runs <python> <work>/tools/verify_ble.py [args], output to <work>/build.nosync/verify_ble.log, last line exit=N.
 * `--work-dir <work>` keeps the bundle away from protected project/volume files; the host verifies USB files
 * over a private local socket and copies the final log back. Startup + child have watchdogs, even while locked.
 * The python path comes from TD_BLE_PYTHON (passed with `open --env`), else $HOME/.local/bin/python3. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <time.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv)
{
    alarm(610);  /* also bounds startup open/spawn calls, before the child watchdog exists */
    char root[PATH_MAX], script[PATH_MAX], log[PATH_MAX], python[PATH_MAX];
    int first_arg;
    /* tools/ble_app/host.py always passes the staged work directory; the bundle lives outside the project. */
    if (argc < 3 || strcmp(argv[1], "--work-dir") || !realpath(argv[2], root)) { return 2; }
    first_arg = 3;
    snprintf(script, sizeof(script), "%s/tools/verify_ble.py", root);
    snprintf(log, sizeof(log), "%s/build.nosync/verify_ble.log", root);
    const char *chosen = getenv("TD_BLE_PYTHON");
    if (chosen && chosen[0]) { snprintf(python, sizeof(python), "%s", chosen); }
    else { snprintf(python, sizeof(python), "%s/.local/bin/python3", getenv("HOME") ? getenv("HOME") : ""); }

    int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { return 2; }
    char **args = calloc((size_t)argc + 3, sizeof(char *));
    if (!args) { return 2; }
    args[0] = python;
    args[1] = "-u";
    args[2] = script;
    for (int i = first_arg; i < argc; i++) { args[i - first_arg + 3] = argv[i]; }
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, fd, 1);
    posix_spawn_file_actions_adddup2(&files, fd, 2);
    posix_spawn_file_actions_addchdir(&files, root);
    pid_t pid;
    int status = 0, rc = posix_spawn(&pid, python, &files, NULL, args, environ);
    posix_spawn_file_actions_destroy(&files);
    free(args);
    int code = rc ? 127 : 1;
    if (!rc) {
        time_t deadline = time(NULL) + 600;
        for (;;) {
            pid_t done = waitpid(pid, &status, WNOHANG);
            if (done == pid) {
                code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                break;
            }
            if (done < 0 && errno != EINTR) { break; }
            if (time(NULL) >= deadline) {
                dprintf(fd, "FAIL test exceeded its 600-second deadline\n");
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                code = 124;
                break;
            }
            struct timespec delay = {0, 100000000};
            nanosleep(&delay, NULL);
        }
    }
    dprintf(fd, "exit=%d\n", code);
    close(fd);
    return code;
}
