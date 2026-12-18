// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the download and copy paths in an ordinary Mac user session.
// xcrun clang -fobjc-arc -framework Foundation -framework CoreServices mac-quarantine-probe.m -o mac-quarantine-probe
#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/xattr.h>
#include <unistd.h>

static BOOL check(NSString *path) {
  // A new URL each time to avoid reading a value cached by the setter.
  NSURL *file = [NSURL fileURLWithPath:path];
  NSDictionary *readBack = nil;
  NSError *error = nil;
  if (![file getResourceValue:&readBack forKey:NSURLQuarantinePropertiesKey error:&error] ||
      ![readBack[(__bridge NSString *)kLSQuarantineAgentNameKey] isEqual:@"iDroidProbe"] ||
      ![readBack[(__bridge NSString *)kLSQuarantineTypeKey] isEqual:(__bridge NSString *)kLSQuarantineTypeWebDownload] ||
      getxattr(file.fileSystemRepresentation, "com.apple.quarantine", NULL, 0, 0, 0) <= 0) {
    fprintf(stderr, "read %s: %s\n", file.fileSystemRepresentation, error.description.UTF8String ?: "missing properties");
    return NO;
  }
  return YES;
}

int main(void) {
  @autoreleasepool {
    char dir[] = "/private/tmp/idroid-download-XXXXXX";
    if (!mkdtemp(dir)) return 2;
    NSString *base = [NSString stringWithUTF8String:dir];
    NSString *source = [base stringByAppendingPathComponent:@"download"];
    NSString *copy = [base stringByAppendingPathComponent:@"copy"];
    NSDictionary *properties = @{
      (__bridge NSString *)kLSQuarantineAgentNameKey: @"iDroidProbe",
      (__bridge NSString *)kLSQuarantineTypeKey: (__bridge NSString *)kLSQuarantineTypeWebDownload,
    };
    NSError *error = nil;
    NSFileManager *fm = [NSFileManager defaultManager];
    BOOL ok = [fm createFileAtPath:source contents:nil attributes:nil] &&
              [[NSURL fileURLWithPath:source] setResourceValue:properties forKey:NSURLQuarantinePropertiesKey error:&error] &&
              check(source) && [fm copyItemAtPath:source toPath:copy error:&error] && check(copy);
    if (error) fprintf(stderr, "%s\n", error.description.UTF8String);
    unlink(copy.fileSystemRepresentation);
    unlink(source.fileSystemRepresentation);
    if (rmdir(dir)) return 2;
    printf("download properties and copy: %s\n", ok ? "ok" : "failed");
    return ok ? 0 : 1;
  }
}
