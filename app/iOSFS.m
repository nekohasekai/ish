//
//  iOSFS.m
//  iSH
//
//  Created by Noah Peeters on 26.10.19.
//

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <sys/stat.h>
#include "SceneDelegate.h"
#include "iOSFS.h"

static NSString *const kMountBookmarks = @"iOS Mount Bookmarks";
#define BOOKMARK_PATH_ENCODING NSISOLatin1StringEncoding

#if ISH_LINUX
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import "LinuxSystem.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/mount.h>
#include "linux/linux_errno.h"

static int64_t linuxErrorFromNSError(NSError *error) {
    for (; error != nil; error = error.userInfo[NSUnderlyingErrorKey]) {
        if ([error.domain isEqualToString:NSPOSIXErrorDomain])
            return -linux_errno((int)error.code);
    }
    return -LINUX_EIO;
}

static void fillLinuxStat(const struct stat *st, struct ish_iosfs_stat *out) {
    *out = (struct ish_iosfs_stat) {
        .ino = st->st_ino,
        .size = st->st_size,
        .blocks = st->st_blocks,
        .blksize = st->st_blksize,
        .mode = st->st_mode,
        .nlink = st->st_nlink,
        .atime_sec = st->st_atimespec.tv_sec,
        .atime_nsec = (uint32_t)st->st_atimespec.tv_nsec,
        .mtime_sec = st->st_mtimespec.tv_sec,
        .mtime_nsec = (uint32_t)st->st_mtimespec.tv_nsec,
        .ctime_sec = st->st_ctimespec.tv_sec,
        .ctime_nsec = (uint32_t)st->st_ctimespec.tv_nsec,
    };
}

@interface IOSFSFileHandle : NSObject
@property int fd;
@property dispatch_semaphore_t closed;
@end

@implementation IOSFSFileHandle
- (void)dealloc {
    close(_fd);
    if (_closed != nil)
        dispatch_semaphore_signal(_closed);
}
@end

@interface IOSFSMount : NSObject
@property NSURL *url;
@property NSData *bookmark;
@property NSString *mountPoint;
@property BOOL unsafe;
@property NSMutableDictionary<NSNumber *, IOSFSFileHandle *> *handles;
@end

@implementation IOSFSMount
@end

@class DirectoryPicker;

static NSMutableDictionary<NSNumber *, IOSFSMount *> *mounts;
static NSMutableDictionary<NSValue *, DirectoryPicker *> *picks;
static uint64_t nextHandle = 1;

__attribute__((constructor)) static void initState(void) {
    mounts = [NSMutableDictionary new];
    picks = [NSMutableDictionary new];
}

static uint32_t registerMount(NSURL *url, NSData *bookmark, NSString *mountPoint, BOOL unsafe) {
    IOSFSMount *mount = [IOSFSMount new];
    mount.url = url;
    mount.bookmark = bookmark;
    mount.mountPoint = mountPoint;
    mount.unsafe = unsafe;
    mount.handles = [NSMutableDictionary new];
    @synchronized (mounts) {
        static uint32_t nextID = 1;
        mounts[@(nextID)] = mount;
        return nextID++;
    }
}

static IOSFSMount *unregisterMount(uint32_t mountID) {
    @synchronized (mounts) {
        IOSFSMount *mount = mounts[@(mountID)];
        [mounts removeObjectForKey:@(mountID)];
        return mount;
    }
}

static void updateBookmarks(void (^update)(NSMutableDictionary<NSString *, NSDictionary *> *bookmarks)) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSMutableDictionary *bookmarks = [[NSUserDefaults.standardUserDefaults dictionaryForKey:kMountBookmarks] mutableCopy] ?: [NSMutableDictionary new];
        update(bookmarks);
        [NSUserDefaults.standardUserDefaults setObject:bookmarks forKey:kMountBookmarks];
    });
}

@interface DirectoryPicker : NSObject <UIDocumentPickerDelegate, UIAdaptivePresentationControllerDelegate>
@property void *cookie;
@property BOOL unsafe;
@property (weak) UIDocumentPickerViewController *picker;
@end

@implementation DirectoryPicker

- (BOOL)take {
    @synchronized (mounts) {
        NSValue *key = [NSValue valueWithPointer:self.cookie];
        if (picks[key] != self)
            return NO;
        [picks removeObjectForKey:key];
        return YES;
    }
}

- (void)present {
    TerminalViewController *terminalViewController = currentTerminalViewController;
    if (terminalViewController == nil) {
        [self finishWithURL:nil error:-LINUX_ENODEV];
        return;
    }
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeFolder]];
    picker.delegate = self;
    picker.presentationController.delegate = self;
    self.picker = picker;
    [terminalViewController presentViewController:picker animated:YES completion:nil];
}

- (void)cancel {
    if (![self take])
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.picker dismissViewControllerAnimated:YES completion:nil];
    });
}

- (void)finishWithURL:(NSURL *)url error:(int64_t)error {
    if (![self take])
        return;
    if (url == nil) {
        linux_iosfs_pick_complete(self.cookie, error, 0);
    } else if (![url startAccessingSecurityScopedResource]) {
        linux_iosfs_pick_complete(self.cookie, -LINUX_EPERM, 0);
    } else {
        NSData *bookmark = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:nil];
        linux_iosfs_pick_complete(self.cookie, 0, registerMount(url, bookmark, nil, self.unsafe));
    }
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    [self finishWithURL:urls.firstObject error:-LINUX_ECANCELED];
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    [self finishWithURL:nil error:-LINUX_ECANCELED];
}

- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
    [self finishWithURL:nil error:-LINUX_ECANCELED];
}

@end

static NSURL *urlForPath(IOSFSMount *mount, const char *path) {
    if (path[0] == '\0')
        return mount.url;
    return [mount.url URLByAppendingPathComponent:[NSFileManager.defaultManager stringWithFileSystemRepresentation:path length:strlen(path)]
                                      isDirectory:NO];
}

static int64_t coordinateRead(IOSFSMount *mount, NSURL *url, int64_t (^block)(NSURL *url)) {
    if (mount.unsafe)
        return block(url);
    NSError *error;
    __block int64_t result;
    [[[NSFileCoordinator alloc] initWithFilePresenter:nil] coordinateReadingItemAtURL:url
                                                                              options:NSFileCoordinatorReadingWithoutChanges
                                                                                error:&error
                                                                           byAccessor:^(NSURL *newURL) {
        result = block(newURL);
    }];
    return error != nil ? linuxErrorFromNSError(error) : result;
}

static int64_t coordinateWrite(IOSFSMount *mount, NSURL *url, NSFileCoordinatorWritingOptions options, int64_t (^block)(NSURL *url)) {
    if (mount.unsafe)
        return block(url);
    NSError *error;
    __block int64_t result;
    [[[NSFileCoordinator alloc] initWithFilePresenter:nil] coordinateWritingItemAtURL:url
                                                                              options:options
                                                                                error:&error
                                                                           byAccessor:^(NSURL *newURL) {
        result = block(newURL);
    }];
    return error != nil ? linuxErrorFromNSError(error) : result;
}

static int64_t statPath(const char *path, struct ish_iosfs_stat *out) {
    struct stat st;
    if (lstat(path, &st) < 0)
        return -linux_errno(errno);
    fillLinuxStat(&st, out);
    return 0;
}

static int openFlags(uint32_t flags) {
    int out = O_CLOEXEC;
    switch (flags & ISH_IOSFS_O_ACCMODE) {
        case ISH_IOSFS_O_WRONLY: out |= O_WRONLY; break;
        case ISH_IOSFS_O_RDWR: out |= O_RDWR; break;
        default: out |= O_RDONLY; break;
    }
    if (flags & ISH_IOSFS_O_CREAT) out |= O_CREAT;
    if (flags & ISH_IOSFS_O_EXCL) out |= O_EXCL;
    if (flags & ISH_IOSFS_O_TRUNC) out |= O_TRUNC;
    if (flags & ISH_IOSFS_O_APPEND) out |= O_APPEND;
    if (flags & ISH_IOSFS_O_DIRECTORY) out |= O_DIRECTORY;
    if (flags & ISH_IOSFS_O_NOFOLLOW) out |= O_NOFOLLOW;
    return out;
}

static int64_t handleOpen(IOSFSMount *mount, struct ish_iosfs_op *op) {
    NSURL *url = urlForPath(mount, op->path);
    int flags = openFlags(op->flags);
    __block int fd;
    __block int64_t result = 0;
    void (^openFile)(NSURL *) = ^(NSURL *url) {
        fd = open(url.fileSystemRepresentation, flags, 0666);
        if (fd < 0) {
            result = -linux_errno(errno);
            return;
        }
        struct stat st;
        fstat(fd, &st);
        fillLinuxStat(&st, op->st);
    };

    dispatch_semaphore_t closed = nil;
    if (mount.unsafe) {
        openFile(url);
    } else {
        closed = dispatch_semaphore_create(0);
        dispatch_semaphore_t opened = dispatch_semaphore_create(0);
        BOOL write = (op->flags & ISH_IOSFS_O_ACCMODE) != ISH_IOSFS_O_RDONLY;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
            NSError *error;
            // The coordination ends when the accessor returns, so it waits for the file to close.
            void (^accessor)(NSURL *) = ^(NSURL *newURL) {
                openFile(newURL);
                dispatch_semaphore_signal(opened);
                if (result == 0)
                    dispatch_semaphore_wait(closed, DISPATCH_TIME_FOREVER);
            };
            if (write)
                [coordinator coordinateWritingItemAtURL:url options:NSFileCoordinatorWritingForMerging error:&error byAccessor:accessor];
            else
                [coordinator coordinateReadingItemAtURL:url options:NSFileCoordinatorReadingWithoutChanges error:&error byAccessor:accessor];
            if (error != nil) {
                result = linuxErrorFromNSError(error);
                dispatch_semaphore_signal(opened);
            }
        });
        dispatch_semaphore_wait(opened, DISPATCH_TIME_FOREVER);
    }
    if (result < 0)
        return result;

    IOSFSFileHandle *handle = [IOSFSFileHandle new];
    handle.fd = fd;
    handle.closed = closed;
    @synchronized (mounts) {
        mount.handles[@(nextHandle)] = handle;
        return nextHandle++;
    }
}

static int64_t handleReaddir(IOSFSMount *mount, struct ish_iosfs_op *op) {
    return coordinateRead(mount, urlForPath(mount, op->path), ^int64_t(NSURL *url) {
        DIR *dir = opendir(url.fileSystemRepresentation);
        if (dir == NULL)
            return -linux_errno(errno);
        uint64_t size = 0;
        struct dirent *ent;
        errno = 0;
        while ((ent = readdir(dir)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            uint64_t length = (sizeof(struct ish_iosfs_dirent) + ent->d_namlen + 7) & ~7ULL;
            if (size + length <= op->size) {
                char *record = (char *)op->buf + size;
                memset(record, 0, length);
                *(struct ish_iosfs_dirent *)record = (struct ish_iosfs_dirent) {
                    .ino = ent->d_ino,
                    .type = ent->d_type,
                    .name_len = ent->d_namlen,
                };
                memcpy(record + sizeof(struct ish_iosfs_dirent), ent->d_name, ent->d_namlen);
            }
            size += length;
        }
        int error = errno;
        closedir(dir);
        if (error != 0)
            return -linux_errno(error);
        if (size > op->size) {
            op->size = size;
            return -LINUX_ERANGE;
        }
        return size;
    });
}

static int64_t handleSetattr(IOSFSMount *mount, struct ish_iosfs_op *op) {
    NSFileCoordinatorWritingOptions options = op->flags & ISH_IOSFS_SETATTR_SIZE ? NSFileCoordinatorWritingForMerging : NSFileCoordinatorWritingContentIndependentMetadataOnly;
    return coordinateWrite(mount, urlForPath(mount, op->path), options, ^int64_t(NSURL *url) {
        const char *path = url.fileSystemRepresentation;
        if (op->flags & ISH_IOSFS_SETATTR_SIZE && truncate(path, op->size) < 0)
            return -linux_errno(errno);
        if (op->flags & ISH_IOSFS_SETATTR_MODE && chmod(path, op->mode & 07777) < 0)
            return -linux_errno(errno);
        struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_OMIT}};
        if (op->flags & ISH_IOSFS_SETATTR_ATIME)
            times[0] = (struct timespec) {op->atime_sec, op->atime_nsec};
        else if (op->flags & ISH_IOSFS_SETATTR_ATIME_NOW)
            times[0].tv_nsec = UTIME_NOW;
        if (op->flags & ISH_IOSFS_SETATTR_MTIME)
            times[1] = (struct timespec) {op->mtime_sec, op->mtime_nsec};
        else if (op->flags & ISH_IOSFS_SETATTR_MTIME_NOW)
            times[1].tv_nsec = UTIME_NOW;
        if ((times[0].tv_nsec != UTIME_OMIT || times[1].tv_nsec != UTIME_OMIT) &&
            utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW) < 0)
            return -linux_errno(errno);
        return statPath(path, op->st);
    });
}

static int64_t handleRename(IOSFSMount *mount, struct ish_iosfs_op *op) {
    NSURL *source = urlForPath(mount, op->path);
    NSURL *destination = urlForPath(mount, op->path2);
    int64_t (^move)(NSURL *, NSURL *) = ^int64_t(NSURL *source, NSURL *destination) {
        if (renamex_np(source.fileSystemRepresentation, destination.fileSystemRepresentation,
                       op->flags & ISH_IOSFS_RENAME_NOREPLACE ? RENAME_EXCL : 0) < 0)
            return -linux_errno(errno);
        return 0;
    };
    if (mount.unsafe)
        return move(source, destination);
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSError *error;
    __block int64_t result;
    [coordinator coordinateWritingItemAtURL:source
                                    options:NSFileCoordinatorWritingForMoving
                           writingItemAtURL:destination
                                    options:NSFileCoordinatorWritingForReplacing
                                      error:&error
                                 byAccessor:^(NSURL *newSource, NSURL *newDestination) {
        [coordinator itemAtURL:newSource willMoveToURL:newDestination];
        result = move(newSource, newDestination);
        if (result == 0)
            [coordinator itemAtURL:newSource didMoveToURL:newDestination];
    }];
    return error != nil ? linuxErrorFromNSError(error) : result;
}

int64_t LinuxIOSFSCall(struct ish_iosfs_op *op) {
    @autoreleasepool {
        switch (op->opcode) {
            case ISH_IOSFS_OP_PICK: {
                DirectoryPicker *picker = [DirectoryPicker new];
                picker.cookie = op->cookie;
                picker.unsafe = op->flags != 0;
                @synchronized (mounts) {
                    picks[[NSValue valueWithPointer:op->cookie]] = picker;
                }
                dispatch_async(dispatch_get_main_queue(), ^{
                    [picker present];
                });
                return 0;
            }
            case ISH_IOSFS_OP_PICK_CANCEL: {
                DirectoryPicker *picker;
                @synchronized (mounts) {
                    picker = picks[[NSValue valueWithPointer:op->cookie]];
                }
                [picker cancel];
                return 0;
            }
            case ISH_IOSFS_OP_UMOUNT: {
                IOSFSMount *mount = unregisterMount(op->mount_id);
                [mount.url stopAccessingSecurityScopedResource];
                NSString *mountPoint = mount.mountPoint;
                if (op->flags != 0 && mountPoint != nil) {
                    updateBookmarks(^(NSMutableDictionary<NSString *, NSDictionary *> *bookmarks) {
                        [bookmarks removeObjectForKey:mountPoint];
                    });
                }
                return 0;
            }
        }

        IOSFSMount *mount;
        @synchronized (mounts) {
            mount = mounts[@(op->mount_id)];
        }
        if (mount == nil)
            return -LINUX_ENODEV;
        switch (op->opcode) {
            case ISH_IOSFS_OP_RECORD_MOUNT: {
                NSString *mountPoint = [NSString stringWithCString:op->path encoding:BOOKMARK_PATH_ENCODING];
                mount.mountPoint = mountPoint;
                NSData *bookmark = mount.bookmark;
                BOOL unsafe = mount.unsafe;
                if (bookmark != nil) {
                    updateBookmarks(^(NSMutableDictionary<NSString *, NSDictionary *> *bookmarks) {
                        bookmarks[mountPoint] = @{@"bookmark": bookmark, @"unsafe": @(unsafe)};
                    });
                }
                return 0;
            }
            case ISH_IOSFS_OP_STATFS: {
                struct statfs st;
                if (statfs(mount.url.fileSystemRepresentation, &st) < 0)
                    return -linux_errno(errno);
                *op->stfs = (struct ish_iosfs_statfs) {
                    .bsize = st.f_bsize,
                    .blocks = st.f_blocks,
                    .bfree = st.f_bfree,
                    .bavail = st.f_bavail,
                    .files = st.f_files,
                    .ffree = st.f_ffree,
                    .namelen = NAME_MAX,
                };
                return 0;
            }
            case ISH_IOSFS_OP_STAT:
                return coordinateRead(mount, urlForPath(mount, op->path), ^int64_t(NSURL *url) {
                    return statPath(url.fileSystemRepresentation, op->st);
                });
            case ISH_IOSFS_OP_OPEN:
                return handleOpen(mount, op);
            case ISH_IOSFS_OP_CLOSE:
                @synchronized (mounts) {
                    [mount.handles removeObjectForKey:@(op->fh)];
                }
                return 0;
            case ISH_IOSFS_OP_READ:
            case ISH_IOSFS_OP_WRITE:
            case ISH_IOSFS_OP_FSYNC: {
                IOSFSFileHandle *handle;
                @synchronized (mounts) {
                    handle = mount.handles[@(op->fh)];
                }
                ssize_t result;
                if (op->opcode == ISH_IOSFS_OP_READ)
                    result = pread(handle.fd, op->buf, op->size, op->offset);
                else if (op->opcode == ISH_IOSFS_OP_WRITE)
                    result = pwrite(handle.fd, op->buf, op->size, op->offset);
                else
                    result = fsync(handle.fd);
                return result < 0 ? -linux_errno(errno) : result;
            }
            case ISH_IOSFS_OP_READDIR:
                return handleReaddir(mount, op);
            case ISH_IOSFS_OP_CREATE:
                return coordinateWrite(mount, urlForPath(mount, op->path), NSFileCoordinatorWritingForMerging, ^int64_t(NSURL *url) {
                    int fd = open(url.fileSystemRepresentation, O_CREAT | O_WRONLY | O_CLOEXEC | (op->flags & ISH_IOSFS_O_EXCL ? O_EXCL : 0), op->mode & 0777);
                    if (fd < 0)
                        return -linux_errno(errno);
                    struct stat st;
                    fstat(fd, &st);
                    close(fd);
                    fillLinuxStat(&st, op->st);
                    return 0;
                });
            case ISH_IOSFS_OP_MKDIR:
                return coordinateWrite(mount, urlForPath(mount, op->path), NSFileCoordinatorWritingForMerging, ^int64_t(NSURL *url) {
                    if (mkdir(url.fileSystemRepresentation, op->mode & 0777) < 0)
                        return -linux_errno(errno);
                    return statPath(url.fileSystemRepresentation, op->st);
                });
            case ISH_IOSFS_OP_UNLINK:
                return coordinateWrite(mount, urlForPath(mount, op->path), NSFileCoordinatorWritingForDeleting, ^int64_t(NSURL *url) {
                    return unlink(url.fileSystemRepresentation) < 0 ? -linux_errno(errno) : 0;
                });
            case ISH_IOSFS_OP_RMDIR:
                return coordinateWrite(mount, urlForPath(mount, op->path), NSFileCoordinatorWritingForDeleting, ^int64_t(NSURL *url) {
                    return rmdir(url.fileSystemRepresentation) < 0 ? -linux_errno(errno) : 0;
                });
            case ISH_IOSFS_OP_RENAME:
                return handleRename(mount, op);
            case ISH_IOSFS_OP_SYMLINK:
                return coordinateWrite(mount, urlForPath(mount, op->path), NSFileCoordinatorWritingForMerging, ^int64_t(NSURL *url) {
                    if (symlink(op->path2, url.fileSystemRepresentation) < 0)
                        return -linux_errno(errno);
                    return statPath(url.fileSystemRepresentation, op->st);
                });
            case ISH_IOSFS_OP_READLINK:
                return coordinateRead(mount, urlForPath(mount, op->path), ^int64_t(NSURL *url) {
                    ssize_t length = readlink(url.fileSystemRepresentation, op->buf, op->size);
                    return length < 0 ? -linux_errno(errno) : length;
                });
            case ISH_IOSFS_OP_LINK: {
                NSURL *source = urlForPath(mount, op->path);
                return coordinateWrite(mount, urlForPath(mount, op->path2), NSFileCoordinatorWritingForMerging, ^int64_t(NSURL *url) {
                    return link(source.fileSystemRepresentation, url.fileSystemRepresentation) < 0 ? -linux_errno(errno) : 0;
                });
            }
            case ISH_IOSFS_OP_SETATTR:
                return handleSetattr(mount, op);
        }
        return -LINUX_ENOSYS;
    }
}

void iosfs_init(void) {
    NSDictionary<NSString *, NSDictionary *> *bookmarks = [NSUserDefaults.standardUserDefaults dictionaryForKey:kMountBookmarks];
    NSMutableDictionary<NSString *, NSDictionary *> *refreshed = [NSMutableDictionary new];
    NSMutableArray<NSString *> *failed = [NSMutableArray new];
    for (NSString *mountPoint in bookmarks) {
        NSData *bookmark = bookmarks[mountPoint][@"bookmark"];
        BOOL unsafe = [bookmarks[mountPoint][@"unsafe"] boolValue];
        BOOL stale;
        NSURL *url = [NSURL URLByResolvingBookmarkData:bookmark options:0 relativeToURL:nil bookmarkDataIsStale:&stale error:nil];
        if (url == nil || ![url startAccessingSecurityScopedResource]) {
            [failed addObject:mountPoint];
            continue;
        }
        if (stale) {
            bookmark = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:nil] ?: bookmark;
            refreshed[mountPoint] = @{@"bookmark": bookmark, @"unsafe": @(unsafe)};
        }
        uint32_t mountID = registerMount(url, bookmark, mountPoint, unsafe);
        int err = linux_iosfs_mount([mountPoint cStringUsingEncoding:BOOKMARK_PATH_ENCODING], mountID, unsafe);
        if (err < 0) {
            NSLog(@"restoring bookmark %@ failed with error %d", mountPoint, err);
            [unregisterMount(mountID).url stopAccessingSecurityScopedResource];
            [failed addObject:mountPoint];
        }
    }
    updateBookmarks(^(NSMutableDictionary<NSString *, NSDictionary *> *bookmarks) {
        [bookmarks addEntriesFromDictionary:refreshed];
        [bookmarks removeObjectsForKeys:failed];
    });
}

void iosfs_clear_all_bookmarks(void) {
    [NSUserDefaults.standardUserDefaults removeObjectForKey:kMountBookmarks];
}

#else

#include "kernel/fs.h"
#include "kernel/errno.h"
#include "fs/path.h"
#include "fs/real.h"

const NSFileCoordinatorWritingOptions NSFileCoordinatorWritingForCreating = NSFileCoordinatorWritingForMerging;

@interface DirectoryPicker : NSObject <UIDocumentPickerDelegate, UIAdaptivePresentationControllerDelegate>

@property NSArray<NSURL *> *urls;
@property lock_t lock;
@property cond_t cond;

@end

@implementation DirectoryPicker

- (instancetype)init {
    if (self = [super init]) {
        lock_init(&_lock);
        cond_init(&_cond);
    }
    return self;
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller {
    [self documentPicker:controller didPickDocumentsAtURLs:@[]];
}

- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
    [self documentPickerWasCancelled:(UIDocumentPickerViewController *)presentationController];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    lock(&_lock);
    self.urls = urls;
    notify(&_cond);
    unlock(&_lock);
}

- (int)askForURL:(NSURL **)url {
    TerminalViewController *terminalViewController = currentTerminalViewController;
    if (!terminalViewController)
        return _ENODEV;

    dispatch_async(dispatch_get_main_queue(), ^(void) {
        UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initWithDocumentTypes:@[ @"public.folder" ] inMode:UIDocumentPickerModeOpen];
        picker.delegate = self;
        if (@available(iOS 13, *)) {
        } else {
            picker.allowsMultipleSelection = YES;
        }
        picker.presentationController.delegate = self;
        [terminalViewController presentViewController:picker animated:true completion:nil];
    });

    lock(&_lock);
    while (_urls == nil) {
        int err = wait_for(&_cond, &_lock, NULL);
        if (err < 0) {
            unlock(&_lock);
            return err;
        }
    }
    NSArray<NSURL *> *urls = _urls;
    _urls = nil;
    unlock(&_lock);
    
    if (@available(iOS 13, *)) {
        assert(urls.count <= 1);
    }
    if (urls.count == 0)
        return _ECANCELED;
    *url = urls[0];
    return 0;
}

- (void)dealloc {
    cond_destroy(&_cond);
}

@end

static NSURL *url_for_mount(struct mount *mount) {
    return (__bridge NSURL *) mount->data;
}

// To avoid locking issues, only access from the main thread
static NSMutableDictionary<NSString *, NSData *> *ios_mount_bookmarks;
static bool mount_from_bookmarks = false; // This is a hack because I am bad at parameter passing
static void sync_bookmarks(void) {
    [NSUserDefaults.standardUserDefaults setObject:ios_mount_bookmarks forKey:kMountBookmarks];
}
void iosfs_init(void) {
    ios_mount_bookmarks = [NSUserDefaults.standardUserDefaults dictionaryForKey:kMountBookmarks].mutableCopy;
    if (ios_mount_bookmarks == nil)
        ios_mount_bookmarks = [NSMutableDictionary new];

    mount_from_bookmarks = true;
    for (NSString *path in ios_mount_bookmarks.allKeys) {
        const char *point = [path cStringUsingEncoding:BOOKMARK_PATH_ENCODING];
        int err = do_mount(&iosfs, point, point, "", 0);
        if (err < 0) {
            NSLog(@"restoring bookmark %@ failed with error %d", path, err);
            [ios_mount_bookmarks removeObjectForKey:path];
        }
    }
    mount_from_bookmarks = false;
    sync_bookmarks();
}

void iosfs_clear_all_bookmarks(void) {
    [ios_mount_bookmarks removeAllObjects];
    sync_bookmarks();
}

static int iosfs_mount(struct mount *mount) {
    NSURL *url = nil;
    if (mount_from_bookmarks) {
        NSString *bookmarkName = [NSString stringWithCString:mount->source encoding:BOOKMARK_PATH_ENCODING];
        url = [NSURL URLByResolvingBookmarkData:ios_mount_bookmarks[bookmarkName]
                                        options:0
                                  relativeToURL:nil
                            bookmarkDataIsStale:NULL
                                          error:nil];
        if (url != nil && ![url startAccessingSecurityScopedResource]) {
            return _EPERM;
        }
    }

    if (url == nil) {
        DirectoryPicker *picker = [DirectoryPicker new];
        int err = [picker askForURL:&url];
        if (err)
            return err;
        if (![url startAccessingSecurityScopedResource])
            return _EPERM;
    }

    // Overwrite url & base path
    mount->data = (void *) CFBridgingRetain(url);
    free((void *) mount->source);
    mount->source = strdup([[url path] UTF8String]);

    if (mount_param_flag(mount->info, "unsafe")) {
        mount->fs = &iosfs_unsafe;
    }

    if (!mount_from_bookmarks) {
        NSData *bookmark = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:nil];
        NSString *path = [NSString stringWithCString:mount->point encoding:BOOKMARK_PATH_ENCODING];
        if (bookmark != nil) {
            dispatch_async(dispatch_get_main_queue(), ^{
                ios_mount_bookmarks[path] = bookmark;
                sync_bookmarks();
            });
        }
    }

    return realfs.mount(mount);
}

static int iosfs_umount(struct mount *mount) {
    NSString *path = [NSString stringWithCString:mount->point encoding:BOOKMARK_PATH_ENCODING];
    dispatch_async(dispatch_get_main_queue(), ^{
        [ios_mount_bookmarks removeObjectForKey:path];
        sync_bookmarks();
    });
    NSURL *url = url_for_mount(mount);
    [url stopAccessingSecurityScopedResource];
    CFBridgingRelease(mount->data);
    return 0;
}

static NSURL *url_for_path_in_mount(struct mount *mount, const char *path) {
    if (path[0] == '/')
        path++;
    return [url_for_mount(mount) URLByAppendingPathComponent:[NSString stringWithUTF8String:path] isDirectory:NO];
}

const char *path_for_url_in_mount(struct mount *mount, NSURL *url, const char *fallback) {
    NSString *mount_path = url_for_mount(mount).path;
    NSString *url_path = url.path;

    // The `/private` prefix is a special case as described in the documentation of `URLByStandardizingPath`.
    if ([mount_path hasPrefix:@"/private/"]) mount_path = [mount_path substringFromIndex:8];
    if ([url_path   hasPrefix:@"/private/"]) url_path   = [url_path   substringFromIndex:8];

    if (![url_path hasPrefix:mount_path])
        return fallback;

    return [url_path substringFromIndex:[mount_path length]].UTF8String;
}

static int iosfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat);
extern const struct fd_ops iosfs_fdops;

static int posixErrorFromNSError(NSError *error) {
    if (error == nil)
        return 0;
    while (error != nil) {
        if ([error.domain isEqualToString:NSPOSIXErrorDomain]) {
            return err_map((int) error.code);
        }
        error = error.userInfo[NSUnderlyingErrorKey];
    }
    return _EINVAL;
}

static int combine_error(NSError *coordinatorError, int err) {
    int posix_error = posixErrorFromNSError(coordinatorError);
    return posix_error ? posix_error : err;
}

static struct fd *iosfs_open(struct mount *mount, const char *path, int flags, int mode) {
    NSURL *url = url_for_path_in_mount(mount, path);

    // FIXME: this does a redundant file coordination operation
    struct statbuf stats;
    int err = iosfs_stat(mount, path, &stats);

    if (err == 0 && S_ISREG(stats.mode)) {
        NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];

        __block NSError *error = nil;
        __block struct fd *fd;
        __block dispatch_semaphore_t file_opened = dispatch_semaphore_create(0);

        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^(void){
            void (^operation)(NSURL *url) = ^(NSURL *url) {
                fd = realfs_open(mount, path_for_url_in_mount(mount, url, path), flags, mode);

                if (IS_ERR(fd)) {
                    dispatch_semaphore_signal(file_opened);
                } else {
                    fd->ops = &iosfs_fdops;
                    dispatch_semaphore_t file_closed = dispatch_semaphore_create(0);
                    fd->data = (__bridge void *) file_closed;
                    dispatch_semaphore_signal(file_opened);
                    dispatch_semaphore_wait(file_closed, DISPATCH_TIME_FOREVER);
                }
            };

            int options;
            if (!(flags & O_WRONLY_) && !(flags & O_RDWR_)) {
                options = NSFileCoordinatorReadingWithoutChanges;
            } else if (flags & O_CREAT_) {
                options = NSFileCoordinatorWritingForCreating;
            } else {
                options = NSFileCoordinatorWritingForMerging;
            }
            [coordinator coordinateReadingItemAtURL:url options:options error:&error byAccessor:operation];
        });
        
        dispatch_semaphore_wait(file_opened, DISPATCH_TIME_FOREVER);

        int posix_error = posixErrorFromNSError(error);
        return posix_error ? ERR_PTR(posix_error) : fd;
    }
        
    struct fd *fd = realfs_open(mount, path, flags, mode);
    if (!IS_ERR(fd))
        fd->ops = &iosfs_fdops;
    return fd;
}

int iosfs_close(struct fd *fd) {
    int err = realfs.close(fd);
    if (fd->data != NULL) {
        dispatch_semaphore_t file_closed = (__bridge dispatch_semaphore_t) fd->data;
        dispatch_semaphore_signal(file_closed);
    }
    return err;
}

static int iosfs_rename(struct mount *mount, const char *src, const char *dst) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *src_url = url_for_path_in_mount(mount, src);
    NSURL *dst_url = url_for_path_in_mount(mount, dst);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:src_url options:NSFileCoordinatorWritingForMoving error:&error byAccessor:^(NSURL *url) {
        [coordinator itemAtURL:url willMoveToURL:dst_url];
        err = realfs.rename(mount, path_for_url_in_mount(mount, url, src), dst);
        [coordinator itemAtURL:url didMoveToURL:dst_url];
    }];

    return combine_error(error, err);
}

static int iosfs_symlink(struct mount *mount, const char *target, const char *link) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *dst_url = url_for_path_in_mount(mount, link);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:dst_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.symlink(mount, path_for_url_in_mount(mount, url, target), link);
    }];

    return combine_error(error, err);
}

static int iosfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.mknod(mount, path_for_url_in_mount(mount, url, path), mode, dev);
    }];

    return combine_error(error, err);
}

static int iosfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingContentIndependentMetadataOnly error:&error byAccessor:^(NSURL *url) {
        err = realfs.setattr(mount, path_for_url_in_mount(mount, url, path), attr);
    }];

    return combine_error(error, err);
}

static int iosfs_fsetattr(struct fd *fd, struct attr attr) {
    return realfs.fsetattr(fd, attr);
}

static ssize_t iosfs_readlink(struct mount *mount, const char *path, char *buf, size_t bufsize) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block ssize_t size;

    [coordinator coordinateReadingItemAtURL:in_url options:NSFileCoordinatorReadingWithoutChanges error:&error byAccessor:^(NSURL *url) {
        size = realfs.readlink(mount, path_for_url_in_mount(mount, url, path), buf, bufsize);
    }];

    int posix_error = posixErrorFromNSError(error);
    return posix_error ? posix_error : size;
}

static int iosfs_getpath(struct fd *fd, char *buf) {
    return realfs.getpath(fd, buf);
}

static int iosfs_link(struct mount *mount, const char *src, const char *dst) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *dst_url = url_for_path_in_mount(mount, dst);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:dst_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.link(mount, src, path_for_url_in_mount(mount, url, dst));
    }];

    return combine_error(error, err);
}

static int iosfs_unlink(struct mount *mount, const char *path) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForDeleting error:&error byAccessor:^(NSURL *url) {
        err = realfs.unlink(mount, path_for_url_in_mount(mount, url, path));
    }];

    return combine_error(error, err);
}

static int iosfs_rmdir(struct mount *mount, const char *path) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForDeleting error:&error byAccessor:^(NSURL *url) {
        err = realfs.rmdir(mount, path_for_url_in_mount(mount, url, path));
    }];

    return combine_error(error, err);
}

static int iosfs_stat(struct mount *mount, const char *path, struct statbuf *fake_stat) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateReadingItemAtURL:in_url options:NSFileCoordinatorReadingWithoutChanges error:&error byAccessor:^(NSURL *url) {
        err = realfs.stat(mount, path_for_url_in_mount(mount, url, path), fake_stat);
    }];

    return combine_error(error, err);
}

static int iosfs_fstat(struct fd *fd, struct statbuf *fake_stat) {
    int err = realfs.fstat(fd, fake_stat);
    return err;
}

static int iosfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingContentIndependentMetadataOnly error:&error byAccessor:^(NSURL *url) {
        err = realfs.utime(mount, path_for_url_in_mount(mount, url, path), atime, mtime);
    }];

    return combine_error(error, err);
}

static int iosfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) {
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSURL *in_url = url_for_path_in_mount(mount, path);

    NSError *error;
    __block int err;

    [coordinator coordinateWritingItemAtURL:in_url options:NSFileCoordinatorWritingForCreating error:&error byAccessor:^(NSURL *url) {
        err = realfs.mkdir(mount, path_for_url_in_mount(mount, url, path), mode);
    }];

    return combine_error(error, err);
}

static int iosfs_flock(struct fd *fd, int operation) {
    return realfs.flock(fd, operation);
}

const struct fs_ops iosfs = {
    .name = "ios", .magic = 0x694f5320,
    .mount = iosfs_mount,
    .umount = iosfs_umount,
    .statfs = realfs_statfs,

    .open = iosfs_open,
    .readlink = iosfs_readlink,
    .link = iosfs_link,
    .unlink = iosfs_unlink,
    .rmdir = iosfs_rmdir,
    .rename = iosfs_rename,
    .symlink = iosfs_symlink,
    .mknod = iosfs_mknod,

    .close = iosfs_close,
    .stat = iosfs_stat,
    .fstat = iosfs_fstat,
    .setattr = iosfs_setattr,
    .fsetattr = iosfs_fsetattr,
    .utime = iosfs_utime,
    .getpath = iosfs_getpath,
    .flock = iosfs_flock,

    .mkdir = iosfs_mkdir,
};

const struct fs_ops iosfs_unsafe = {
    .name = "ios-unsafe", .magic = 0x694f5321,
    .mount = iosfs_mount,
    .umount = iosfs_umount,
    .statfs = realfs_statfs,

    .open = realfs_open,
    .readlink = realfs_readlink,
    .link = realfs_link,
    .unlink = realfs_unlink,
    .rmdir = realfs_rmdir,
    .rename = realfs_rename,
    .symlink = realfs_symlink,
    .mknod = realfs_mknod,

    .close = realfs_close,
    .stat = realfs_stat,
    .fstat = realfs_fstat,
    .setattr = realfs_setattr,
    .fsetattr = realfs_fsetattr,
    .utime = realfs_utime,
    .getpath = realfs_getpath,
    .flock = realfs_flock,

    .mkdir = realfs_mkdir,
};

const struct fd_ops iosfs_fdops = {
    .read = realfs_read,
    .write = realfs_write,
    .readdir = realfs_readdir,
    .telldir = realfs_telldir,
    .seekdir = realfs_seekdir,
    .lseek = realfs_lseek,
    .mmap = realfs_mmap,
    .poll = realfs_poll,
    .fsync = realfs_fsync,
    .close = iosfs_close,
    .getflags = realfs_getflags,
    .setflags = realfs_setflags,
};
#endif
