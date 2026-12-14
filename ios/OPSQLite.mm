#import "OPSQLite.h"
#import "../cpp/OPSqlite.hpp"
#import <OPSQLiteSpec/OPSQLiteSpec.h>
#import <React/RCTLog.h>
#import <React/RCTUtils.h>
#import <ReactCommon/RCTTurboModuleWithJSIBindings.h>
#import <jsi/jsi.h>

// OPSQLite is a TurboModule (rather than a legacy RCTBridgeModule) so React
// Native can still create it once its legacy module interop is removed
// (RCT_REMOVE_LEGACY_MODULE_INTEROP): codegenConfig.ios.modulesProvider in
// package.json maps the module to this class, and getTurboModule: returns the
// codegen'd JSI spec. RN hands us the runtime and call invoker through
// installJSIBindingsWithRuntime:callInvoker:, which replaces reaching into
// the bridge proxy for them.
@interface OPSQLite () <NativeOPSQLiteSpec, RCTTurboModuleWithJSIBindings> {
  // This generation's liveness flag. Set by install(), consumed by
  // invalidate() -- kept as a plain ivar (not routed through the JS
  // runtime) because invalidate() runs with no Runtime reference at all,
  // and this module instance is itself per-generation: RN constructs a
  // fresh one for every new RCTInstance.
  std::shared_ptr<std::atomic<bool>> _generationAlive;
  // Set by installJSIBindingsWithRuntime:callInvoker:, which RN calls on the
  // JS thread right after creating this module and before JS can call any of
  // its methods. Both outlive this module instance.
  facebook::jsi::Runtime *_runtime;
  std::shared_ptr<facebook::react::CallInvoker> _callInvoker;
}
@end

@implementation OPSQLite

RCT_EXPORT_MODULE()

+ (BOOL)requiresMainQueueSetup {
  return YES;
}

- (facebook::react::ModuleConstants<JS::NativeOPSQLite::Constants>)
    constantsToExport {
  NSArray *libraryPaths = NSSearchPathForDirectoriesInDomains(
      NSLibraryDirectory, NSUserDomainMask, true);
  NSString *libraryPath = [libraryPaths objectAtIndex:0];

  NSArray *documentPaths = NSSearchPathForDirectoriesInDomains(
      NSDocumentDirectory, NSUserDomainMask, true);
  NSString *documentPath = [documentPaths objectAtIndex:0];
  return facebook::react::typedConstants<JS::NativeOPSQLite::Constants>(
      {.IOS_DOCUMENT_PATH = documentPath, .IOS_LIBRARY_PATH = libraryPath});
}

- (facebook::react::ModuleConstants<JS::NativeOPSQLite::Constants>)
    getConstants {
  return [self constantsToExport];
}

- (void)installJSIBindingsWithRuntime:(facebook::jsi::Runtime &)runtime
                          callInvoker:
                              (const std::shared_ptr<facebook::react::CallInvoker>
                                   &)callInvoker {
  _runtime = &runtime;
  _callInvoker = callInvoker;
}

- (NSNumber *)install {
  if (_runtime == nullptr) {
    RCTLogError(@"[OP-SQLITE] install() was called before React Native "
                @"installed the module into its JS runtime");
    return @false;
  }

  auto &runtime = *_runtime;
  auto callInvoker = _callInvoker;

  // Get appGroupID value from Info.plist using key "AppGroup"
  NSString *appGroupID =
      [[NSBundle mainBundle] objectForInfoDictionaryKey:@"OPSQLite_AppGroup"];
  NSString *documentPath;

  if (appGroupID != nil) {
    // Get the app groups container storage url
    NSFileManager *fileManager = [NSFileManager defaultManager];
    NSURL *storeUrl = [fileManager
        containerURLForSecurityApplicationGroupIdentifier:appGroupID];

    if (storeUrl == nil) {
      NSLog(@"OP-SQLite: Invalid AppGroup ID provided (%@). Check the "
            @"value of "
            @"\"AppGroup\" in your Info.plist file",
            appGroupID);
      return @false;
    }

    documentPath = [storeUrl path];
  } else {
    NSArray *paths = NSSearchPathForDirectoriesInDomains(
        NSLibraryDirectory, NSUserDomainMask, true);
    documentPath = [paths objectAtIndex:0];
  }

#ifdef OP_SQLITE_USE_SQLITE_VEC
  NSString *sqlitevec_bundle_path =
      [[[NSBundle mainBundle] privateFrameworksPath]
          stringByAppendingPathComponent:@"sqlitevec.framework"];
  NSBundle *libsqlitevec_bundle =
      [NSBundle bundleWithPath:sqlitevec_bundle_path];
  NSString *sqlite_vec_path = [libsqlitevec_bundle pathForResource:@"sqlitevec"
                                                            ofType:@""];
#else
  NSString *sqlite_vec_path = @"";
#endif

  _generationAlive =
      opsqlite::install(runtime, callInvoker, [documentPath UTF8String],
                        [sqlite_vec_path UTF8String]);
  return @true;
}

- (NSString *)getDylibPath:(NSString *)bundleId
              resourceName:(NSString *)resourceName {
  NSString *bundle_path = [[[NSBundle mainBundle] privateFrameworksPath]
      stringByAppendingPathComponent:[NSString stringWithFormat:@"%@.framework",
                                                                resourceName]];
  NSBundle *bundle = [NSBundle bundleWithPath:bundle_path];
  NSString *path = [bundle pathForResource:resourceName ofType:@""];
  return path;
}

- (void)moveAssetsDatabase:(JS::NativeOPSQLite::SpecMoveAssetsDatabaseArgs &)args
                   resolve:(RCTPromiseResolveBlock)resolve
                    reject:(RCTPromiseRejectBlock)reject {
  NSString *documentPath = [NSSearchPathForDirectoriesInDomains(
      NSLibraryDirectory, NSUserDomainMask, true) objectAtIndex:0];

  NSString *filename = args.filename();
  BOOL overwrite = args.overwrite().value_or(false);

  NSString *sourcePath = [[NSBundle mainBundle] pathForResource:filename
                                                         ofType:nil];

  NSString *destinationPath =
      [documentPath stringByAppendingPathComponent:filename];

  NSError *error;
  NSFileManager *fileManager = [NSFileManager defaultManager];
  if ([fileManager fileExistsAtPath:destinationPath]) {
    if (overwrite) {
      [fileManager removeItemAtPath:destinationPath error:&error];
      if (error) {
        NSLog(@"Error: %@", error);
        resolve(@false);
        return;
      }
    } else {
      resolve(@true);
      return;
    }
  }

  [fileManager copyItemAtPath:sourcePath toPath:destinationPath error:&error];
  if (error) {
    NSLog(@"Error: %@", error);
    resolve(@false);
    return;
  }
  resolve(@true);
  return;
}

- (void)invalidate {
  opsqlite::invalidate(_generationAlive);
  _generationAlive = nullptr;
}

- (std::shared_ptr<facebook::react::TurboModule>)getTurboModule:
    (const facebook::react::ObjCTurboModule::InitParams &)params {
  return std::make_shared<facebook::react::NativeOPSQLiteSpecJSI>(params);
}

+ (void)expoUpdatesWorkaround {
  NSArray *paths = NSSearchPathForDirectoriesInDomains(NSLibraryDirectory,
                                                       NSUserDomainMask, true);
  NSString *documentPath = [paths objectAtIndex:0];
  opsqlite::expoUpdatesWorkaround([documentPath UTF8String]);
}

@end
