// SPDX-License-Identifier: Apache-2.0
// Link with DXMT's native cache.c and SQLite to measure cache insertion latency.
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import <mach/mach_time.h>
#import <assert.h>

@interface CacheReader : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (dispatch_data_t)get:(NSData *)key;
@end
@interface CacheWriter : NSObject
- (instancetype)initWithPath:(NSString *)path version:(uint64_t)version;
- (void)set:(NSData *)key value:(dispatch_data_t)value;
@end

enum { entries = 32, payloadSize = 64 * 1024, trials = 24 };

int main(int argc, const char *argv[]) {
  assert(argc == 2);
  mach_timebase_info_data_t timebase;
  assert(mach_timebase_info(&timebase) == KERN_SUCCESS);
  for (unsigned trial = 0; trial < trials; ++trial) {
    @autoreleasepool {
      NSString *path = [NSString stringWithFormat:@"%s/shaders-%u.db", argv[1], trial];
      CacheWriter *writer = [[CacheWriter alloc] initWithPath:path version:1];
      assert(writer);
      uint8_t payload[payloadSize];
      for (uint64_t index = 0; index < entries; ++index) {
        memset(payload, index, sizeof(payload));
        dispatch_data_t value = dispatch_data_create(payload, sizeof(payload), NULL, NULL);
        uint64_t keyBytes = index;
        NSData *key = [[NSData alloc] initWithBytesNoCopy:&keyBytes length:sizeof(keyBytes)
                                           freeWhenDone:NO];
        uint64_t start = mach_continuous_time();
        [writer set:key value:value];
        uint64_t duration = mach_continuous_time() - start;
        printf("%.3f\n", duration * (double)timebase.numer / timebase.denom / 1000.0);
        [key release];
        dispatch_release(value);
      }
      [writer release];  // Teardown must finish accepted writes.
      CacheReader *reader = [[CacheReader alloc] initWithPath:path version:1];
      assert(reader);
      for (uint64_t index = 0; index < entries; ++index) {
        NSData *key = [NSData dataWithBytes:&index length:sizeof(index)];
        dispatch_data_t value = [reader get:key];
        assert(value && dispatch_data_get_size(value) == payloadSize);
        const void *bytes;
        size_t length;
        dispatch_data_t flat = dispatch_data_create_map(value, &bytes, &length);
        memset(payload, index, sizeof(payload));
        assert(length == sizeof(payload) && memcmp(bytes, payload, sizeof(payload)) == 0);
        dispatch_release(flat);
        dispatch_release(value);
      }
      [reader release];
      NSFileManager *files = NSFileManager.defaultManager;
      for (NSString *suffix in @[@"", @"-lock", @"-wal", @"-shm"]) {
        [files removeItemAtPath:[path stringByAppendingString:suffix] error:NULL];
      }
    }
  }
}
