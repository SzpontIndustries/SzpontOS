#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

extern int rename_program_main(int argc, char **argv);

static int fail_source;
static int fail_directory;
static char events[16];
static size_t event_count;

int __real_fsync(int fd);
int __wrap_fsync(int fd)
{
    struct stat st;

    if (fstat(fd, &st) < 0)
        abort();
    if (S_ISDIR(st.st_mode)) {
        events[event_count++] = 'D';
        if (fail_directory) {
            fail_directory = 0;
            errno = EIO;
            return -1;
        }
    } else {
        events[event_count++] = 'F';
        if (fail_source) {
            fail_source = 0;
            errno = EIO;
            return -1;
        }
    }
    return __real_fsync(fd);
}

int __real_rename(const char *old, const char *new);
int __wrap_rename(const char *old, const char *new)
{
    events[event_count++] = 'R';
    return __real_rename(old, new);
}

static void require(int condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

static void write_file(const char *name, const char *contents)
{
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require(fd >= 0, "create file");
    require(write(fd, contents, strlen(contents)) == (ssize_t)strlen(contents),
            "write file");
    require(close(fd) == 0, "close file");
}

static void require_contents(const char *name, const char *expected)
{
    char contents[128];
    int fd = open(name, O_RDONLY);
    ssize_t length;

    require(fd >= 0, "open result");
    length = read(fd, contents, sizeof(contents));
    require(length == (ssize_t)strlen(expected), "result length");
    require(memcmp(contents, expected, (size_t)length) == 0, "result contents");
    require(close(fd) == 0, "close result");
}

static int invoke(int fail_file, int fail_dir, char *diagnostic, size_t size)
{
    char *argv[] = { (char *)"rename", (char *)"--fsync", (char *)"source",
                     (char *)"target", NULL };
    FILE *capture = tmpfile();
    int saved_stderr;
    int status;
    size_t length;

    require(capture != NULL, "create diagnostic capture");
    saved_stderr = dup(STDERR_FILENO);
    require(saved_stderr >= 0, "duplicate stderr");
    require(dup2(fileno(capture), STDERR_FILENO) >= 0, "capture stderr");
    fail_source = fail_file;
    fail_directory = fail_dir;
    event_count = 0;
    status = rename_program_main(4, argv);
    events[event_count] = '\0';
    fflush(stderr);
    require(dup2(saved_stderr, STDERR_FILENO) >= 0, "restore stderr");
    require(close(saved_stderr) == 0, "close saved stderr");
    require(fseek(capture, 0, SEEK_SET) == 0, "rewind diagnostic capture");
    length = fread(diagnostic, 1, size - 1, capture);
    diagnostic[length] = '\0';
    require(fclose(capture) == 0, "close diagnostic capture");
    return status;
}

static void reset_files(void)
{
    unlink("source");
    unlink("target");
    write_file("source", "new data\n");
    write_file("target", "old data\n");
}

int main(void)
{
    char directory[] = "rename-fsync-XXXXXX";
    char diagnostic[256];

    require(mkdtemp(directory) != NULL, "create temporary directory");
    require(chdir(directory) == 0, "enter temporary directory");

    reset_files();
    require(invoke(0, 0, diagnostic, sizeof(diagnostic)) == 0, "successful status");
    require(strcmp(events, "FRD") == 0 && event_count == 3,
            "successful fsync and rename order");
    require_contents("target", "new data\n");
    require(access("source", F_OK) < 0 && errno == ENOENT, "successful source removal");

    reset_files();
    require(invoke(1, 0, diagnostic, sizeof(diagnostic)) == 1, "source EIO status");
    require(strcmp(events, "F") == 0 && event_count == 1,
            "source EIO stops before rename");
    require(strstr(diagnostic, "rename: fsync source") != NULL,
            "source EIO diagnostic");
    require_contents("source", "new data\n");
    require_contents("target", "old data\n");

    reset_files();
    require(invoke(0, 1, diagnostic, sizeof(diagnostic)) == 1, "directory EIO status");
    require(strcmp(events, "FRD") == 0 && event_count == 3,
            "directory fsync follows rename");
    require(strstr(diagnostic, "rename: fsync directory") != NULL,
            "directory EIO diagnostic");
    require(access("source", F_OK) < 0 && errno == ENOENT, "directory EIO source removal");
    require_contents("target", "new data\n");

    require(unlink("target") == 0, "remove test target");
    require(chdir("..") == 0, "leave temporary directory");
    require(rmdir(directory) == 0, "remove temporary directory");
    puts("PASS: rename --fsync file and directory durability contract");
    return 0;
}
