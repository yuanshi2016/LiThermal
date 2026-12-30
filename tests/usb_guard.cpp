// Exercise the real spawned guard and parent-death path. Only the gadget
// operations are mocked. The lock and recovery record are private files.
#include "usbGuard.h"
#include "usbGadget.h"
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace usb
{
Gadget::~Gadget() = default;
bool Gadget::recover()
{
    int fd = ::open("report", O_CREAT | O_WRONLY | O_APPEND, 0600);
    assert(fd >= 0 && ::write(fd, "R", 1) == 1 && !::close(fd));
    // First recovery attempt after a simulated failure can legitimately
    // find a controller still detaching.
    return ::unlink("retry") != 0;
}
}

static void expect(off_t count)
{
    struct stat st{};
    if (count)
        assert(!stat("report", &st) && st.st_size == count);
    else
        assert(stat("report", &st) < 0 && errno == ENOENT);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !std::strcmp(argv[1], "--usb-watch"))
        _exit(usb::Guard::watch(argv[2][0] - '0'));
    char name[] = "/tmp/lithermal-guard-XXXXXX";
    assert(mkdtemp(name) && !chdir(name));
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0));
    usb::Guard owner, other;
    assert(!owner.alive());
    assert(!symlink("other", "lock") && !owner.start() && !unlink("lock"));
    assert(owner.start() && owner.alive());
    assert(!other.start() && owner.alive());
    assert(owner.finish(true));
    assert(!owner.alive());
    expect(0);
    assert(other.start());
    int retry = creat("retry", 0600);
    assert(retry >= 0 && !close(retry));
    assert(other.finish(false));
    expect(2);
    // Bypass every C++ destructor. The child's socket must reach EOF,
    // including when other files were open at the time of the spawn.
    pid_t app = fork();
    assert(app >= 0);
    if (!app)
    {
        assert(owner.start() && owner.alive());
        _exit(23);
    }
    int status;
    assert(waitpid(app, &status, 0) == app && WIFEXITED(status) && WEXITSTATUS(status) == 23);
    assert(waitpid(-1, &status, 0) > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    expect(3);
    assert(owner.start() && owner.finish(true));
    expect(3);
    assert(!unlink("lock") && !unlink("report") && !chdir("/") && !rmdir(name));
    puts("PASS guard handshake, exclusive ownership, explicit retry, abrupt exit and reacquisition");
}
