// SPDX-License-Identifier: MIT
// Windfall.app: macOS installs a driver extension only at the request of the app that contains it.
// Usage: /Applications/Windfall.app/Contents/MacOS/Windfall install|uninstall
#import <Foundation/Foundation.h>
#import <SystemExtensions/SystemExtensions.h>

@interface Request : NSObject <OSSystemExtensionRequestDelegate>
@end
@implementation Request
- (OSSystemExtensionReplacementAction)request:(OSSystemExtensionRequest *)request
                  actionForReplacingExtension:(OSSystemExtensionProperties *)existing
                                withExtension:(OSSystemExtensionProperties *)ext {
    return OSSystemExtensionReplacementActionReplace;
}
- (void)requestNeedsUserApproval:(OSSystemExtensionRequest *)request {
    puts("Allow Windfall in System Settings > General > Login Items & Extensions > Driver Extensions. Waiting...");
    fflush(stdout);
}
- (void)request:(OSSystemExtensionRequest *)request didFinishWithResult:(OSSystemExtensionRequestResult)result {
    puts(result == OSSystemExtensionRequestWillCompleteAfterReboot ? "Done after the next restart" : "Done");
    exit(0);
}
- (void)request:(OSSystemExtensionRequest *)request didFailWithError:(NSError *)error {
    fprintf(stderr, "macOS refused: %s (%s %ld)\n", error.localizedDescription.UTF8String, error.domain.UTF8String,
            (long)error.code);
    exit(1);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        const BOOL install = argc == 2 && !strcmp(argv[1], "install");
        if (!install && (argc != 2 || strcmp(argv[1], "uninstall"))) {
            fprintf(stderr, "usage: %s install|uninstall\n", argv[0]);
            return 2;
        }
        NSString *driver = @"org.windfall.mac.driver";
        OSSystemExtensionRequest *request =
            install ? [OSSystemExtensionRequest activationRequestForExtension:driver queue:dispatch_get_main_queue()]
                    : [OSSystemExtensionRequest deactivationRequestForExtension:driver queue:dispatch_get_main_queue()];
        static Request *delegate; // the request holds it weakly
        delegate = [Request new];
        request.delegate = delegate;
        [OSSystemExtensionManager.sharedManager submitRequest:request];
    }
    dispatch_main();
}
