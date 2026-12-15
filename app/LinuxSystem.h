#if ISH_LINUX
#import <Foundation/Foundation.h>
#include "linux/linux.h"

NS_ASSUME_NONNULL_BEGIN

void ISHJITBootstrapUnsandboxed(int argc, char *_Nonnull argv[_Nonnull]);

int LinuxBoot(void);
bool LinuxRunning(void);
dispatch_queue_t LinuxQueue(void);
void LinuxLocationKeepAliveEnded(void);

NS_ASSUME_NONNULL_END
#endif
