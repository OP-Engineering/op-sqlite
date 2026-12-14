import { TurboModuleRegistry, type TurboModule } from 'react-native';

// Codegen reads this spec to generate the iOS TurboModule (NativeOPSQLiteSpec /
// NativeOPSQLiteSpecJSI) that ios/OPSQLite.mm conforms to, so it has to match
// the native methods exactly.
export interface Spec extends TurboModule {
  // each platform only exports its own paths
  getConstants: () => {
    IOS_DOCUMENT_PATH?: string;
    IOS_LIBRARY_PATH?: string;
    ANDROID_DATABASE_PATH?: string;
    ANDROID_FILES_PATH?: string;
    ANDROID_EXTERNAL_FILES_PATH?: string;
  };

  install(): boolean;

  getDylibPath(bundleId: string, resourceName: string): string;

  moveAssetsDatabase(args: {
    filename: string;
    path?: string;
    overwrite?: boolean;
  }): Promise<boolean>;
}

export default TurboModuleRegistry.getEnforcing<Spec>('OPSQLite');
