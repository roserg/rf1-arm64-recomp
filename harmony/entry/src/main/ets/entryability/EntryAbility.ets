import { AbilityConstant, UIAbility, Want } from '@kit.AbilityKit';
import { display, window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';
import rf from 'librf1.so';

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    AppStorage.setOrCreate('filesDir', this.context.filesDir);
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    try {
      const d = display.getDefaultDisplaySync();
      if (d && d.width > 0 && d.height > 0) {
        const lw = Math.max(d.width, d.height);
        const lh = Math.min(d.width, d.height);
        AppStorage.setOrCreate('deviceNativeW', lw);
        AppStorage.setOrCreate('deviceNativeH', lh);
        rf.displaySize(lw, lh);
      }
      if (d && d.refreshRate > 0) {
        rf.refresh(d.refreshRate);
      }
    } catch (e) {
      hilog.warn(0x5246, 'RF1', 'display query failed');
    }

    windowStage.getMainWindow().then((win: window.Window) => {
      win.setWindowLayoutFullScreen(true);
      win.setWindowSystemBarEnable([]);
      win.setPreferredOrientation(window.Orientation.AUTO_ROTATION_LANDSCAPE);
      win.setWindowKeepScreenOn(true);
      try {
        const props = win.getWindowProperties();
        if (props && props.id > 0) {
          AppStorage.setOrCreate('mainWindowId', props.id);
        }
      } catch (e) {
        hilog.warn(0x5246, 'RF1', 'window id query failed');
      }
    }).catch((e: Error) => {
      hilog.warn(0x5246, 'RF1', 'window setup failed: %{public}s', e.message);
    });

    windowStage.on('windowStageEvent', (ev: window.WindowStageEventType) => {
      if (ev === window.WindowStageEventType.SHOWN) {
        rf.focus(2);
      } else if (ev === window.WindowStageEventType.ACTIVE) {
        rf.focus(3);
      } else if (ev === window.WindowStageEventType.INACTIVE) {
        rf.focus(0);
      } else if (ev === window.WindowStageEventType.HIDDEN) {
        rf.focus(1);
      }
    });

    windowStage.loadContent('pages/Index');
  }
}
