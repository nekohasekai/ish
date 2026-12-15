#if ISH_LINUX
#import "LinuxSystem.h"
#import "AppDelegate.h"
#import "CurrentRoot.h"
#import "LocationDevice.h"
#import "Roots.h"
#import "UserPreferences.h"
#import "iOSFS.h"
#import <Network/Network.h>
#import <UIKit/UIKit.h>

#include <crt_externs.h>
#include <dlfcn.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/sysctl.h>
#include <sys/wait.h>

static _Atomic bool running;
static bool suspended;
static UIBackgroundTaskIdentifier backgroundTask;
static uint64_t backgroundGeneration;
static nw_path_monitor_t pathMonitor;

dispatch_queue_t LinuxQueue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("app.ish.linux", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

bool LinuxRunning(void) {
    return running;
}

#pragma mark - JIT

// <sys/ptrace.h> and <sys/codesign.h>, which the iOS SDK leaves out.
enum {
    PT_TRACE_ME = 0,
    PT_DETACH = 11,
    CS_OPS_STATUS = 0,
    CS_DEBUGGED = 0x10000000,
};

static bool isProcessTraced(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info = {0};
    size_t size = sizeof(info);
    return sysctl(mib, 4, &info, &size, NULL, 0) == 0 && (info.kp_proc.p_flag & P_TRACED) != 0;
}

static bool isProcessCodeSigningDebugged(void) {
    int (*csops)(pid_t, uint32_t, void *, size_t) = dlsym(RTLD_DEFAULT, "csops");
    uint32_t flags = 0;
    return csops(getpid(), CS_OPS_STATUS, &flags, sizeof(flags)) == 0 && (flags & CS_DEBUGGED) != 0;
}

static bool isUnsandboxed(void) {
    CFTypeRef (*createFromSelf)(CFAllocatorRef) = dlsym(RTLD_DEFAULT, "SecTaskCreateFromSelf");
    CFTypeRef (*copyValueForEntitlement)(CFTypeRef, CFStringRef, CFErrorRef *) = dlsym(RTLD_DEFAULT, "SecTaskCopyValueForEntitlement");
    CFTypeRef task = createFromSelf(NULL);
    CFTypeRef value = copyValueForEntitlement(task, CFSTR("com.apple.private.security.no-sandbox"), NULL);
    CFRelease(task);
    bool unsandboxed = value == kCFBooleanTrue;
    if (value != NULL)
        CFRelease(value);
    return unsandboxed;
}

// Before iOS 26, a process may run code it writes once a child it spawned asked to be traced by it.
void ISHJITBootstrapUnsandboxed(int argc, char *argv[]) {
#if !TARGET_OS_SIMULATOR
    static const char childArgument[] = "--ish-enable-jit";
    int (*ptrace)(int, pid_t, caddr_t, int) = dlsym(RTLD_DEFAULT, "ptrace");
    if (argc == 2 && strcmp(argv[1], childArgument) == 0)
        _exit(ptrace(PT_TRACE_ME, 0, NULL, 0) == 0 ? 0 : 1);
    if (@available(iOS 26.0, *))
        return;
    if (isProcessTraced() || isProcessCodeSigningDebugged() || !isUnsandboxed())
        return;
    char *childArgv[] = {argv[0], (char *)childArgument, NULL};
    pid_t pid;
    if (posix_spawn(&pid, argv[0], NULL, NULL, childArgv, *_NSGetEnviron()) != 0)
        return;
    int status;
    if (waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status)) {
        ptrace(PT_DETACH, pid, NULL, 0);
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
    }
#endif
}

static void prepareJIT(void) {
    if (linux_jit_prepared())
        return;
    char *error;
    if (!linux_jit_prepare(&error)) {
        NSLog(@"Interpreting, as code cannot be compiled: %s", error);
        free(error);
    }
}

#pragma mark - Kernel callbacks

static void kernelLog(const char *data, size_t length) {
    @autoreleasepool {
        NSLog(@"%.*s", (int)length, data);
    }
}

static void kernelPanic(const char *message) {
    @autoreleasepool {
        NSString *reason = @(message);
        dispatch_async(dispatch_get_main_queue(), ^{
            [NSNotificationCenter.defaultCenter postNotificationName:KernelPanicNotification
                                                              object:nil
                                                            userInfo:@{@"message": reason}];
        });
    }
}

static void kernelStopped(bool reboot) {
    running = false;
    dispatch_async(dispatch_get_main_queue(), ^{
        [(AppDelegate *)UIApplication.sharedApplication.delegate exitApp];
    });
}

static size_t pasteboardRead(char *data, size_t size) {
    @autoreleasepool {
        NSData *text = [UIPasteboard.generalPasteboard.string dataUsingEncoding:NSUTF8StringEncoding];
        [text getBytes:data length:MIN(size, text.length)];
        return text.length;
    }
}

static void pasteboardWrite(const char *data, size_t size) {
    @autoreleasepool {
        NSString *text = [[NSString alloc] initWithBytes:data length:size encoding:NSUTF8StringEncoding];
        dispatch_async(dispatch_get_main_queue(), ^{
            UIPasteboard.generalPasteboard.string = text;
        });
    }
}

static size_t consoleRoom(void *opaque) {
    return SIZE_MAX;
}

static void consoleOutput(void *opaque, const char *data, size_t size) {
    @autoreleasepool {
        NSLog(@"%.*s", (int)size, data);
    }
}

#pragma mark - Background

static void endBackgroundTask(void) {
    if (backgroundTask != UIBackgroundTaskInvalid) {
        [UIApplication.sharedApplication endBackgroundTask:backgroundTask];
        backgroundTask = UIBackgroundTaskInvalid;
    }
}

static void suspend(void) {
    if (!suspended && !LinuxLocationKeepingBackgroundAlive()) {
        suspended = true;
        linux_suspend();
    }
}

static void syncAndSuspend(void) {
    uint64_t generation = backgroundGeneration;
    backgroundTask = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Sync" expirationHandler:^{
        suspend();
        endBackgroundTask();
    }];
    if (backgroundTask == UIBackgroundTaskInvalid) {
        suspend();
        return;
    }
    dispatch_async(LinuxQueue(), ^{
        linux_sync();
        linux_reclaim(false);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != backgroundGeneration)
                return;
            suspend();
            endBackgroundTask();
        });
    });
}

void LinuxLocationKeepAliveEnded(void) {
    if (UIApplication.sharedApplication.applicationState == UIApplicationStateBackground &&
        backgroundTask == UIBackgroundTaskInvalid && !suspended)
        syncAndSuspend();
}

#pragma mark - Boot

static NSString *hostname(void) {
    NSString *hostname = UserPreferences.shared.hostnameOverride;
    return hostname.length ? hostname : @"ish";
}

int LinuxBoot(void) {
    backgroundTask = UIBackgroundTaskInvalid;
    prepareJIT();

    NSArray<NSString *> *command = UserPreferences.shared.bootCommand;
    const char *init[command.count + 1];
    for (NSUInteger i = 0; i < command.count; i++)
        init[i] = command[i].UTF8String;
    init[command.count] = NULL;
    struct linux_terminal_callbacks console = {.room = consoleRoom, .output = consoleOutput};
    int err = linux_boot(&(struct linux_config) {
        .root = [Roots.instance rootUrl:Roots.instance.defaultRoot].fileSystemRepresentation,
        .init = init,
        .hostname = hostname().UTF8String,
        .block_device_pairing = true,
        .consoles = {console, console, console, console, console, console},
        .log = kernelLog,
        .panic = kernelPanic,
        .stopped = kernelStopped,
        .pasteboard_read = pasteboardRead,
        .pasteboard_write = pasteboardWrite,
        .location_start = LinuxLocationStart,
        .location_stop = LinuxLocationStop,
        .iosfs_call = LinuxIOSFSCall,
    });
    if (err < 0)
        return err;
    running = true;

    pathMonitor = nw_path_monitor_create();
    nw_path_monitor_set_queue(pathMonitor, LinuxQueue());
    nw_path_monitor_set_update_handler(pathMonitor, ^(nw_path_t path) {
        linux_refresh_network();
    });
    nw_path_monitor_start(pathMonitor);
    dispatch_async(LinuxQueue(), ^{
        FsInitialize();
        iosfs_init();
    });

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        syncAndSuspend();
    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        backgroundGeneration++;
        endBackgroundTask();
        if (suspended) {
            suspended = false;
            linux_resume();
        }
        linux_set_hostname(hostname().UTF8String);
    }];
    [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        dispatch_async(LinuxQueue(), ^{
            prepareJIT();
        });
    }];
    [center addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        if (!running || suspended)
            return;
        dispatch_async(LinuxQueue(), ^{
            linux_reclaim(true);
        });
    }];
    [center addObserverForName:UIApplicationWillTerminateNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        dispatch_semaphore_t synced = dispatch_semaphore_create(0);
        dispatch_async(LinuxQueue(), ^{
            linux_sync();
            dispatch_semaphore_signal(synced);
        });
        dispatch_semaphore_wait(synced, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }];
    return 0;
}
#endif
