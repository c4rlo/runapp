#include "cmdline.h"
#include "dbus.h"
#include "verbose.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <ios>
#include <iostream>
#include <memory>
#include <optional>
#include <print>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

extern "C" {
#include <fcntl.h>
#include <sys/pidfd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
}


namespace {

namespace fs = std::filesystem;


int throwSystemError(std::string_view operation, int code)
{
    throw std::system_error(code, std::generic_category(),
                            std::format("failed to {}", operation));
}


struct FdGuard {
    int fd;
    ~FdGuard() {
        if (close(fd) != 0) {
            std::println(std::cerr, "Failed to close file descriptor: {}",
                         std::generic_category().message(errno));
        }
    }
};


std::optional<std::string> envDesktopEntryID()
{
    const char* envValue = std::getenv("DESKTOP_ENTRY_ID");
    if (!envValue) {
        envValue = std::getenv("FUZZEL_DESKTOP_FILE_ID");
    }

    if (envValue) {
        std::string_view entryID = envValue, ext = ".desktop";
        if (entryID.ends_with(ext)) {
            entryID.remove_suffix(ext.length());
            return std::string(entryID);
        }
    }

    return {};
}


bool canExecute(const fs::path& path, std::error_code& ec)
{
    // Check that the given path points to a regular file that is executable
    // by the current effective uid/gid.
    // Note that glibc includes an 'euidaccess()' function, but we don't use
    // it because its implementation appears incomplete (does not check ACLs).

    const int fd = open(path.c_str(), O_PATH);
    if (fd == -1) {
        ec = std::make_error_code(std::errc(errno));
        return false;
    }
    const FdGuard fdGuard{fd};

    struct stat st;
    if (faccessat(fd, "", X_OK, AT_EMPTY_PATH | AT_EACCESS) != 0 || fstat(fd, &st) != 0) {
        ec = std::make_error_code(std::errc(errno));
        return false;
    }

    if (!S_ISREG(st.st_mode)) {
        ec = std::make_error_code(std::errc::permission_denied);
        return false;
    }

    return true;
}


fs::path findExecutableInCwd(std::string_view filename)
{
    const fs::path path(filename);
    std::error_code ec;
    if (!canExecute(path, ec)) {
        throw std::system_error(ec, std::string(filename));
    }
    return path;
}


fs::path findExecutableInSearchPath(std::string_view basename)
{
    const char* searchPath = std::getenv("PATH");

    std::unique_ptr<char[]> searchPathBuf;
    if (!searchPath) {
        const std::size_t len = confstr(_CS_PATH, nullptr, 0);
        searchPathBuf = std::make_unique_for_overwrite<char[]>(len);
        if (0 == confstr(_CS_PATH, searchPathBuf.get(), len)) {
            throwSystemError("determine PATH system fallback value", errno);
        }
        searchPath = searchPathBuf.get();
        verbosePrintln("PATH is not defined, using system fallback value {}", searchPath);
    }

    for (const auto path : std::string_view(searchPath) | std::views::split(':')) {
        const auto candidate = fs::path(std::string_view(path)) / basename;
        std::error_code ec;
        if (canExecute(candidate, ec)) {
            return candidate;
        }
    }

    throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory),
                            std::string(basename));
}


DBusMessage buildStartRequest(DBus& bus, const char* unitName, const char* description,
                              const CmdlineArgs& args)
{
    // Call user systemd via D-Bus. If args.isScope, the call will be approximately
    // equivalent to:
    //
    //   systemd-run --user --unit=${unitName} --description=${description}
    //     --quiet [--slice=${slice}] --collect
    //     --scope
    //     -- ${argv[1:]}
    //
    // Otherwise, the call will correspond to:
    //
    //   systemd-run --user --unit=${unitName} --description=${description}
    //     --quiet [--slice=${slice}] --collect
    //     --service-type=exec --property=ExitType=cgroup
    //     -- ${argv[1:]}
    //
    // In the former case, instead of passing ExecStart=, we pass a reference to
    // our own PID in PIDFDs=, and we'll then ultimately execute the target program
    // directly.

    DBusMessage req = bus.createMethodCall(
            "org.freedesktop.systemd1",
            "/org/freedesktop/systemd1",
            "org.freedesktop.systemd1.Manager",
            "StartTransientUnit");
    req.append("ss", unitName, "fail"); // 'name' and 'mode' args

    // Begin unit properties ('properties' arg)
    req.openContainer('a', "(sv)");  // array of struct { key:string, value:variant }
    req.append("(sv)", "Description", "s", description);
    req.append("(sv)", "CollectMode", "s", "inactive-or-failed");
    if (args.slice) {
        req.append("(sv)", "Slice", "s", *args.slice);
    }

    if (args.isScope) {
        const int pfd = pidfd_open(getpid(), 0);
        if (pfd == -1) {
            throwSystemError("get pidfd", errno);
        }
        const FdGuard pfdGuard{pfd};
        req.append("(sv)", "PIDFDs", "ah", 1, pfd);  // this duplicates the pfd file descriptor
    }
    else {
        req.append("(sv)", "Type", "s", "exec");
        req.append("(sv)", "ExitType", "s", "cgroup");

        const std::string_view arg0 = args.args[0];
        const fs::path execPath = fs::absolute(
                arg0.contains('/')
                ? findExecutableInCwd(arg0)
                : findExecutableInSearchPath(arg0));
        verbosePrintln("Resolved executable {} to {}", arg0, execPath.native());

        // Begin ExecStart= property
        req.openContainer('r', "sv");  // struct { key:string, value:variant }
        req.append("s", "ExecStart");
        req.openContainer('v', "a(sasb)");  // variant type: array of
                                            // { executable:string, argv:array{string}, ignoreFailure:bool }
        req.openContainer('a', "(sasb)");   // begin the above array (which will contain a single element)
        req.openContainer('r', "sasb");     // begin array element struct
        req.append("s", execPath.c_str());  // executable
        req.openContainer('a', "s");  // begin argv
        for (const char* arg : args.args) {
            req.append("s", arg);
        }
        req.closeContainer();  // end argv
        req.append("b", 0);    // ignoreFailure = false
        req.closeContainer();  // end array element struct
        req.closeContainer();  // end array
        req.closeContainer();  // end variant
        req.closeContainer();  // end key-value struct
        // End ExecStart= property

        if (args.workingDir) {
            req.append("(sv)", "WorkingDirectory", "s",
                       fs::absolute(*args.workingDir).c_str());
        }

        if (!args.env.empty()) {
            req.openContainer('r', "sv");  // struct { key:string, value:variant }
            req.append("s", "Environment");
            req.openContainer('v', "as");  // variant type: array of string
            req.openContainer('a', "s");   // begin array
            for (const char* env : args.env) {
                req.append("s", env);
            }
            req.closeContainer();  // end array
            req.closeContainer();  // end variant
            req.closeContainer();  // end struct
        }
    }

    req.closeContainer();
    // End 'properties' arg

    req.append("a(sa(sv))", 0); // 'aux' arg is unused

    return req;
}


std::string buildUnitName(const std::string& appName, const CmdlineArgs& args)
{
    // https://systemd.io/DESKTOP_ENVIRONMENTS/#xdg-unit-naming-convention-for-apps
    // states conventions that we follow here.

    // https://www.freedesktop.org/software/systemd/man/latest/systemd.unit.html#Description says:
    //   The total length of the unit name including the suffix must not exceed 255 characters.
    // Account for the random separator, the 16 hex digits and the unit suffix.
    const std::string_view unitSuffix = args.isScope ? ".scope" : ".service";
    const std::size_t maxPrefixLen = 255 - 1 - 16 - unitSuffix.size();

    std::string unitPrefix = "app-";

    // Optimistically assume that every app-name byte can be copied as-is.
    unitPrefix.reserve(std::min(unitPrefix.size() + appName.size(), maxPrefixLen));

    // The legal characters and escaping mechanism are specified at:
    // https://www.freedesktop.org/software/systemd/man/latest/systemd.unit#String%20Escaping%20for%20Inclusion%20in%20Unit%20Names

    constexpr std::string_view hexDigits = "0123456789abcdef";
    bool isFirstChar = true;
    for (const char c : appName) {
        // systemd requires an otherwise-safe '.' to be escaped at the start of a string.
        const bool isSafe =
                ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9')
                || c == '_' || c == ':'
                || (c == '.' && !isFirstChar);
        const std::size_t encodedLen = isSafe ? 1 : 4;
        if (unitPrefix.size() + encodedLen > maxPrefixLen) {
            break;
        }

        if (isSafe) {
            unitPrefix += static_cast<char>(c);
        }
        else {
            unitPrefix.reserve(unitPrefix.size() + encodedLen);
            unitPrefix += "\\x";
            const auto byte = static_cast<unsigned char>(c);
            unitPrefix += hexDigits[byte >> 4U];
            unitPrefix += hexDigits[byte & 0x0fU];
        }
        isFirstChar = false;
    }

    std::uint64_t randU64;
    if (getentropy(&randU64, sizeof randU64) != 0) {
        throwSystemError("get random bytes", errno);
    }

    const char randomSeparator = args.isScope ? '-' : '@';
    return std::format("{}{}{:016x}{}", unitPrefix, randomSeparator, randU64, unitSuffix);
}


void startUnit(const char* unitName, const char* description, const CmdlineArgs& args)
{
    DBus bus = DBus::systemdUserBus();

    const DBusMessage req = buildStartRequest(bus, unitName, description, args);

    // Set up D-Bus signal handlers so we get to know about the result of
    // starting the job.

    std::string jobPath, jobResult;

    const auto onJobRemoved = bus.createHandler([&jobPath, &jobResult](DBusMessage& msg) {
        const char *sigPath{}, *sigResult{};
        msg.read("uoss", nullptr, &sigPath, nullptr, &sigResult);
        if (jobPath == sigPath) {
            jobResult = sigResult;
        }
    });
    bus.matchSignalAsync("org.freedesktop.systemd1",
                         "/org/freedesktop/systemd1",
                         "org.freedesktop.systemd1.Manager", "JobRemoved",
                         onJobRemoved);

    const auto onDisconnected = bus.createHandler([&jobResult](DBusMessage&) {
        if (jobResult.empty()) {
            jobResult = "disconnected";
        }
    });
    bus.matchSignalAsync(
        "org.freedesktop.DBus.Local", nullptr, "org.freedesktop.DBus.Local",
        "Disconnected", onDisconnected);

    if (args.isScope) {
        verbosePrintln("Starting {} as {}; will execute: {}.", description, unitName, args.args);
    }
    else {
        verbosePrintln("Launching {} as {}: {}.", description, unitName, args.args);
    }

    const auto onStartResponse = bus.createHandler([&jobPath](DBusMessage& resp) {
        const char *path{};
        resp.read("o", &path);
        jobPath = path;
    });
    bus.callAsync(req, onStartResponse);

    bus.driveUntil([&] { return !jobResult.empty(); });

    if (jobResult == "failed") {
        throw std::runtime_error("startup failure");
    }
    if (jobResult != "done") {
        throw std::runtime_error(jobResult);
    }
}


void executeCommand(const CmdlineArgs& args)
{
    if (args.workingDir) {
        if (chdir(*args.workingDir) != 0) {
            throwSystemError("chdir", errno);
        }
    }
    for (const char* env : args.env) {
        if (putenv(const_cast<char*>(env)) != 0) {
            throwSystemError("putenv", errno);
        }
    }
    execvp(args.args[0], const_cast<char**>(args.args.data()));
    throwSystemError("execute program", errno);
}


void notifyErrorFreedesktop(const std::string& errmsg, const std::optional<std::string>& desktopID)
try {
    DBus bus = DBus::defaultUserBus();

    DBusMessage req = bus.createMethodCall(
            "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications",
            "Notify");

    // app_name=null, replaces_id=0, app_icon=null, summary=errmsg,
    // body=null, actions=null
    req.append("susssas", nullptr, 0, nullptr, errmsg.c_str(), nullptr, nullptr);

    // hints
    req.openContainer('a', "{sv}");
    if (desktopID) {
        req.append("{sv}", "desktop-entry", "s", desktopID->c_str());
    }
    req.append("{sv}", "urgency", "y", 2);  // 2=critical
    req.closeContainer();

    // expire_timeout
    req.append("i", 0);  // 0 means never expire

    bool done = false;
    const auto onResponse = bus.createHandler([&done](DBusMessage&) { done = true; });
    bus.callAsync(req, onResponse);
    bus.driveUntil([&] { return done; });
}
catch (const std::exception& e) {
    std::println(std::cerr, "Failed to notify user of error via org.freedesktop.Notifications: {}",
                 e.what());
}

} // namespace


int main(int argc, char* argv[])
{
    std::ios::sync_with_stdio(false);  // We only use C++ streams.
    std::cout << std::unitbuf;  // Enable flush after output for cout (like cerr).

    CmdlineArgs args;
    if (auto a = parseArgs(argc, argv)) {
        args = std::move(*a);
    }
    else {
        return 2;
    }

    if (args.isHelp) {
        return 0;
    }

    g_verbose = args.isVerbose;

    const std::optional<std::string> desktopID = envDesktopEntryID();
    const std::string appName =
            desktopID ? *desktopID : fs::path(args.args[0]).filename().native();

    const char* description = args.description.value_or(appName.c_str());

    try {
        // Start transient systemd unit (.service or .scope).
        const std::string unitName = buildUnitName(appName, args);
        startUnit(unitName.c_str(), description, args);

        if (args.isScope) {
            // For a scope unit, we now need to execute the command ourselves.
            verbosePrintln("Executing {}.", args.args[0]);
            executeCommand(args);
        }
        else {
            verbosePrintln("Success.");
        }
    }
    catch (const std::exception& e) {
        const std::string errmsg =
                std::format("Failed to start {}: {}", description, e.what());
        std::println(std::cerr, "{}", errmsg);
        if (!isatty(STDIN_FILENO)) {
            verbosePrintln("Notifying user of error via org.freedesktop.Notifications.");
            notifyErrorFreedesktop(errmsg, desktopID);
        }
        return 1;
    }
}
