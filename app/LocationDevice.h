//
//  LocationDevice.h
//  iSH
//
//  Created by Theodore Dubois on 10/20/19.
//

#if ISH_LINUX
#include <stdbool.h>

void LinuxLocationStart(void);
void LinuxLocationStop(void);
bool LinuxLocationKeepingBackgroundAlive(void);
#else
extern struct dev_ops location_dev;
#endif
