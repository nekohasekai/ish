//
//  Terminal.m
//  iSH
//
//  Created by Theodore Dubois on 10/18/17.
//

#import "Terminal.h"
#import "DelayedUITask.h"
#import "UserPreferences.h"
#if ISH_LINUX
#import "LinuxSystem.h"
#else
#include "fs/devices.h"
#include "fs/tty.h"
#endif

#if !ISH_LINUX
extern struct tty_driver ios_pty_driver;
typedef struct tty *tty_t;
#else
typedef struct linux_terminal *tty_t;
#endif

@interface Terminal () <WKScriptMessageHandler> {
#if !ISH_LINUX
    lock_t _dataLock;
    cond_t _dataConsumed;
#endif
}

@property BOOL loaded;
@property (nonatomic) tty_t tty;
// lock with dataLock for !linux and @synchronized(self) for linux
@property (nonatomic) NSMutableData *pendingData;
// sending output is an asynchronous thing due to javascript, this is used to ensure it doesn't happen twice at once
@property (nonatomic) BOOL outputInProgress;

@property DelayedUITask *refreshTask;
@property DelayedUITask *scrollToBottomTask;

@property BOOL applicationCursor;

#if !ISH_LINUX
@property NSNumber *terminalsKey;
#endif
@property NSUUID *uuid;

@end

@implementation WeakScriptMessageHandler {
    __weak id <WKScriptMessageHandler> _handler;
}
- (instancetype)initWithHandler:(id <WKScriptMessageHandler>)handler {
    if (self = [super init]) {
        _handler = handler;
    }
    return self;
}
- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    [_handler userContentController:userContentController didReceiveScriptMessage:message];
}
@end

@interface CustomWebView : WKWebView
@end
@implementation CustomWebView
- (BOOL)becomeFirstResponder {
    if (@available(iOS 13.4, *)) {
        return [super becomeFirstResponder];
    }
    return NO;
}

- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
    if (action == @selector(copy:) || action == @selector(paste:)) {
        return NO;
    }
    return [super canPerformAction:action withSender:sender];
}
@end

@implementation Terminal
@synthesize webView = _webView;

static const int BUF_SIZE = 1<<14;

#if !ISH_LINUX
static NSMapTable<NSNumber *, Terminal *> *terminals;
#endif
static NSMapTable<NSUUID *, Terminal *> *terminalsByUUID;

- (instancetype)init {
    if (self = [super init]) {
        self.pendingData = [[NSMutableData alloc] initWithCapacity:BUF_SIZE];
        self.refreshTask = [[DelayedUITask alloc] initWithTarget:self action:@selector(refresh)];
        self.scrollToBottomTask = [[DelayedUITask alloc] initWithTarget:self action:@selector(scrollToBottom)];
#if !ISH_LINUX
        lock_init(&_dataLock);
        cond_init(&_dataConsumed);
#endif

        self.uuid = [NSUUID UUID];
        @synchronized (Terminal.class) {
            [terminalsByUUID setObject:self forKey:self.uuid];
        }
    }
    return self;
}

#if !ISH_LINUX
- (instancetype)initWithType:(int)type number:(int)num {
    @synchronized (Terminal.class) {
        NSNumber *key = @(dev_make(type, num));
        Terminal *terminal = [terminals objectForKey:key];
        if (terminal)
            return terminal;

        if (self = [self init]) {
            self.terminalsKey = key;
            [terminals setObject:self forKey:key];
        }
        return self;
    }
}
#endif

- (WKWebView *)webView {
    if (_webView == nil) {
        WKWebViewConfiguration *config = [WKWebViewConfiguration new];
        id <WKScriptMessageHandler> handler = [[WeakScriptMessageHandler alloc] initWithHandler:self];
        [config.userContentController addScriptMessageHandler:handler name:@"load"];
        [config.userContentController addScriptMessageHandler:handler name:@"log"];
        [config.userContentController addScriptMessageHandler:handler name:@"sendInput"];
        [config.userContentController addScriptMessageHandler:handler name:@"resize"];
        [config.userContentController addScriptMessageHandler:handler name:@"propUpdate"];
        // Make the web view really big so that if a program tries to write to the terminal before it's displayed, the text probably won't wrap too badly.
        CGRect webviewSize = CGRectMake(0, 0, 10000, 10000);
        _webView = [[CustomWebView alloc] initWithFrame:webviewSize configuration:config];
        if (@available(macOS 13.3, iOS 16.4, tvOS 16.4, *))
            _webView.inspectable = YES;
        _webView.scrollView.scrollEnabled = NO;
        NSURL *xtermHtmlFile = [NSBundle.mainBundle URLForResource:@"term" withExtension:@"html"];
        [_webView loadFileURL:xtermHtmlFile allowingReadAccessToURL:xtermHtmlFile];
    }
    return _webView;
}

#if !ISH_LINUX
+ (Terminal *)createPseudoTerminal:(struct tty **)tty {
    *tty = pty_open_fake(&ios_pty_driver);
    if (IS_ERR(*tty))
        return nil;
    return (__bridge Terminal *) (*tty)->data;
}
#endif

- (void)setTty:(tty_t)tty {
    @synchronized (self) {
        _tty = tty;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        [self syncWindowSize];
    });
}

- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    if ([message.name isEqualToString:@"load"]) {
        self.loaded = YES;
        [self.refreshTask schedule];
        // make sure this setting works if it's set before loading
        self.enableVoiceOverAnnounce = self.enableVoiceOverAnnounce;
    } else if ([message.name isEqualToString:@"log"]) {
        NSLog(@"%@", message.body);
    } else if ([message.name isEqualToString:@"sendInput"]) {
        NSData *data = [message.body dataUsingEncoding:NSUTF8StringEncoding];
        [self sendInput:data];
    } else if ([message.name isEqualToString:@"resize"]) {
        [self syncWindowSize];
    } else if ([message.name isEqualToString:@"propUpdate"]) {
        [self setValue:message.body[1] forKey:message.body[0]];
    }
}

- (void)syncWindowSize {
    [self.webView evaluateJavaScript:@"exports.getSize()" completionHandler:^(NSArray<NSNumber *> *dimensions, NSError *error) {
        if (error != nil)
            return;
        int cols = dimensions[0].intValue;
        int rows = dimensions[1].intValue;
#if !ISH_LINUX
        if (self.tty == NULL)
            return;
        lock(&self.tty->lock);
        tty_set_winsize(self.tty, (struct winsize_) {.col = cols, .row = rows});
        unlock(&self.tty->lock);
#else
        @synchronized (self) {
            if (self->_tty != NULL)
                linux_terminal_resize(self->_tty, (uint32_t)cols, (uint32_t)rows);
        }
#endif
    }];
}

- (void)setEnableVoiceOverAnnounce:(BOOL)enableVoiceOverAnnounce {
    _enableVoiceOverAnnounce = enableVoiceOverAnnounce;
    [self.webView evaluateJavaScript:[NSString stringWithFormat:@"term.setAccessibilityEnabled(%@)",
                                      enableVoiceOverAnnounce ? @"true" : @"false"]
                   completionHandler:nil];
}

- (int)sendOutput:(const void *)buf length:(int)len {
#if !ISH_LINUX
    lock(&_dataLock);
    if (!NSThread.isMainThread) {
        // The main thread is the only one that can unblock this, so sleeping here would be a deadlock.
        // The only reason for this to be called on the main thread is if input is echoed.
        while (_pendingData.length > BUF_SIZE)
            wait_for_ignore_signals(&_dataConsumed, &_dataLock, NULL);
    }
    [_pendingData appendBytes:buf length:len];
    [self.refreshTask schedule];
    unlock(&_dataLock);
#else
    @synchronized (self) {
        int room = [self roomForOutput];
        if (len > room)
            len = room;
        if (len > 0) {
            [_pendingData appendBytes:buf length:len];
            [_refreshTask schedule];
        }
    }
#endif
    return len;
}

#if ISH_LINUX
- (int)roomForOutput {
    @synchronized (self) {
        if (_pendingData.length > BUF_SIZE)
            return 0;
        return BUF_SIZE - (int) _pendingData.length;
    }
}
#endif

- (void)sendInput:(NSData *)input {
#if !ISH_LINUX
    if (self.tty == NULL)
        return;
    tty_input(self.tty, input.bytes, input.length, 0);
#else
    @synchronized (self) {
        if (_tty == NULL)
            return;
        linux_terminal_input(_tty, input.bytes, input.length);
    }
#endif
    [self.webView evaluateJavaScript:@"exports.setUserGesture()" completionHandler:nil];
    [self.scrollToBottomTask schedule];
}

- (void)scrollToBottom {
    [self.webView evaluateJavaScript:@"exports.scrollToBottom()" completionHandler:nil];
}

- (NSString *)arrow:(char)direction {
    return [NSString stringWithFormat:@"\x1b%c%c", self.applicationCursor ? 'O' : '[', direction];
}

- (void)refresh {
    if (!self.loaded)
        return;

#if !ISH_LINUX
    lock(&_dataLock);
    if (_outputInProgress) {
        [self.refreshTask schedule];
        unlock(&_dataLock);
        return;
    }
    NSData *data = _pendingData;
    _pendingData = [[NSMutableData alloc] initWithCapacity:BUF_SIZE];
    _outputInProgress = YES;
    notify(&self->_dataConsumed);
    unlock(&_dataLock);
#else
    NSData *data;
    @synchronized (self) {
        if (_outputInProgress) {
            [self.refreshTask schedule];
            return;
        }
        data = _pendingData;
        _pendingData = [[NSMutableData alloc] initWithCapacity:BUF_SIZE];
        _outputInProgress = YES;
        if (self->_tty)
            linux_terminal_ready(self->_tty);
    }
#endif

    NSString *dataString = [[NSString alloc] initWithBytes:data.bytes length:data.length encoding:NSISOLatin1StringEncoding];
    // escape for javascript. only have to worry about the first 256 codepoints, because of the latin-1 encoding.
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\r" withString:@"\\r"];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\n" withString:@"\\n"];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    NSString *jsToEvaluate = [NSString stringWithFormat:@"exports.write(\"%@\")", dataString];
    [self.webView evaluateJavaScript:jsToEvaluate completionHandler:^(id result, NSError *error) {
#if !ISH_LINUX
        lock(&self->_dataLock);
        self->_outputInProgress = NO;
        unlock(&self->_dataLock);
#else
        @synchronized (self) {
            self->_outputInProgress = NO;
        }
#endif
        if (error != nil) {
            NSLog(@"error sending bytes to the terminal: %@", error);
            return;
        }
    }];
}

+ (void)convertCommand:(NSArray<NSString *> *)command toArgs:(char *)argv limitSize:(size_t)maxSize {
    char *p = argv;
    for (NSString *cmd in command) {
        const char *c = cmd.UTF8String;
        // Save space for the final NUL byte in argv
        while (p < argv + maxSize - 1 && (*p++ = *c++));
        // If we reach the end of the buffer, the last string still needs to be
        // NUL terminated
        *p = '\0';
    }
    // Add the final NUL byte to argv
    *++p = '\0';
}

#if !ISH_LINUX
+ (Terminal *)terminalWithType:(int)type number:(int)number {
    return [[Terminal alloc] initWithType:type number:number];
}
#endif

+ (Terminal *)terminalWithUUID:(NSUUID *)uuid {
    @synchronized (Terminal.class) {
        return [terminalsByUUID objectForKey:uuid];
    }
}

#if ISH_LINUX
- (void)closeSession {
    tty_t tty;
    @synchronized (self) {
        tty = _tty;
        _tty = NULL;
    }
    if (tty != NULL) {
        linux_terminal_close(tty);
        CFRelease((__bridge CFTypeRef)self);
    }
}

static size_t terminalRoom(void *opaque) {
    return (size_t)[(__bridge Terminal *)opaque roomForOutput];
}

static void terminalOutput(void *opaque, const char *bytes, size_t size) {
    @autoreleasepool {
        [(__bridge Terminal *)opaque sendOutput:bytes length:(int)size];
    }
}

static void sessionExited(void *opaque) {
    Terminal *terminal = (__bridge Terminal *)opaque;
    dispatch_async(LinuxQueue(), ^{
        [terminal closeSession];
    });
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:SessionExitedNotification object:terminal];
    });
}

- (void)startSession:(NSArray<NSString *> *)command completion:(void (^)(int error))completion {
    dispatch_async(LinuxQueue(), ^{
        const char *argv[command.count + 1];
        for (NSUInteger i = 0; i < command.count; i++)
            argv[i] = command[i].UTF8String;
        argv[command.count] = NULL;
        const char *envp[] = {
            "TERM=xterm-256color",
            "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
            "HOME=/root",
            "USER=root",
            "SHELL=/bin/sh",
            NULL,
        };
        struct linux_terminal_callbacks callbacks = {
            .opaque = (__bridge_retained void *)self,
            .room = terminalRoom,
            .output = terminalOutput,
            .exited = sessionExited,
        };
        struct linux_terminal *tty;
        int pid = linux_session_start(argv, envp, "/root", 80, 24, &callbacks, &tty);
        if (pid < 0) {
            CFRelease(callbacks.opaque);
        } else {
            self.tty = tty;
            linux_terminal_ready(tty);
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            completion(pid < 0 ? pid : 0);
        });
    });
}
#endif

- (void)destroy {
#if !ISH_LINUX
    tty_t tty = self.tty;
    if (tty != NULL) {
        lock(&tty->lock);
        tty_hangup(tty);
        unlock(&tty->lock);
    }
    @synchronized (Terminal.class) {
        [terminals removeObjectForKey:self.terminalsKey];
    }
#else
    dispatch_async(LinuxQueue(), ^{
        [self closeSession];
    });
#endif
}

+ (void)initialize {
    if (self == Terminal.class) {
#if !ISH_LINUX
        terminals = [NSMapTable strongToWeakObjectsMapTable];
#endif
        terminalsByUUID = [NSMapTable strongToWeakObjectsMapTable];
    }
}

@end

#if ISH_LINUX
NSString *const SessionExitedNotification = @"SessionExitedNotification";
#else
static int ios_tty_init(struct tty *tty) {
    // This is called with ttys_lock but that results in deadlock since the main thread can also acquire ttys_lock. So release it.
    unlock(&ttys_lock);
    void (^init_block)(void) = ^{
        Terminal *terminal = [Terminal terminalWithType:tty->type number:tty->num];
        tty->data = (void *) CFBridgingRetain(terminal);
        terminal.tty = tty;
    };
    if ([NSThread isMainThread])
        init_block();
    else
        dispatch_sync(dispatch_get_main_queue(), init_block);

    lock(&ttys_lock);
    return 0;
}

static int ios_tty_write(struct tty *tty, const void *buf, size_t len, bool blocking) {
    Terminal *terminal = (__bridge Terminal *) tty->data;
    return [terminal sendOutput:buf length:(int) len];
}

static void ios_tty_cleanup(struct tty *tty) {
    Terminal *terminal = CFBridgingRelease(tty->data);
    tty->data = NULL;
    terminal.tty = NULL;
}

struct tty_driver_ops ios_tty_ops = {
    .init = ios_tty_init,
    .write = ios_tty_write,
    .cleanup = ios_tty_cleanup,
};
DEFINE_TTY_DRIVER(ios_console_driver, &ios_tty_ops, TTY_CONSOLE_MAJOR, 64);
struct tty_driver ios_pty_driver = {.ops = &ios_tty_ops};
#endif
