//
//  main.m
//  iSH
//
//  Created by Theodore Dubois on 10/17/17.
//

#import <UIKit/UIKit.h>
#import "AppDelegate.h"
#import "ExceptionExfiltrator.h"
#if ISH_LINUX
#import "LinuxSystem.h"
#endif

int main(int argc, char * argv[]) {
#if ISH_LINUX
    ISHJITBootstrapUnsandboxed(argc, argv);
#endif
    NSSetUncaughtExceptionHandler(iSHExceptionHandler);
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
