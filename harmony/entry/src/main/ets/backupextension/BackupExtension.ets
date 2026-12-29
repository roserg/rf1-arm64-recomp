import { BackupExtensionAbility, BundleVersion } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

export default class BackupExtension extends BackupExtensionAbility {
  async onBackup(): Promise<void> {
    hilog.info(0x5246, 'RF1', 'backup saves');
  }

  async onRestore(bundleVersion: BundleVersion): Promise<void> {
    hilog.info(0x5246, 'RF1', 'restore from %{public}s', bundleVersion.name);
  }
}
