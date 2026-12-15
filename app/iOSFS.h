//
//  iOSFS.h
//  iSH
//
//  Created by Noah Peeters on 26.10.19.
//

#if ISH_LINUX
#include "linux/kernel/drivers/iosfs.h"

int64_t LinuxIOSFSCall(struct ish_iosfs_op *op);
#else
extern const struct fs_ops iosfs;
extern const struct fs_ops iosfs_unsafe;
#endif

void iosfs_init(void);
void iosfs_clear_all_bookmarks(void); // for recovery
