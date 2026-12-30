import rf from 'librf1.so';
import { fileIo, fileUri, fileShare, picker } from '@kit.CoreFileKit';
import { common } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { pointer } from '@kit.InputKit';
import { sensor } from '@kit.SensorServiceKit';
import { display } from '@kit.ArkUI';

@Entry
@Component
struct Index {
  @State started: boolean = false;
  @State status: string = 'Initializing Red Faction HarmonyOS runtime...';
  @State gpu: string = 'Waiting for GLES3 surface...';
  @State currentFps: number = 0;
  @State currentRes: string = '1280x800';
  @State resNotice: string = '';
  @State gameFolder: string = '';
  @State showControls: boolean = false;
  @State showGamepad: boolean = false;
  @State isCrouching: boolean = false;
  @State cursorLocked: boolean = false;
  @State mouseHoverSeen: boolean = false;
  @State gamepadState: number = 0;
  @State mouseSens: number = 1.0;
  @State lookSens: number = 1.0;
  @State gyroMode: number = 0; // 0=OFF, 1=ON, 2=ADS/Fire
  @State gyroSens: number = 1.0;
  @State gyroInvertY: boolean = false;
  @State lanIp: string = '';
  @State activeMod: string = '';
  @State modList: string[] = [];
  @State customLevels: string[] = [];
  @State queuedLevel: string = '';

  private filesDir: string = AppStorage.get<string>('filesDir') ?? '';
  private deviceNativeW: number = Math.max(640, AppStorage.get<number>('deviceNativeW') ?? 2560);
  private deviceNativeH: number = Math.max(480, AppStorage.get<number>('deviceNativeH') ?? 1600);
  private deviceHalfW: number = Math.max(640, Math.floor((AppStorage.get<number>('deviceNativeW') ?? 2560) / 2) & ~1);
  private deviceHalfH: number = Math.max(480, Math.floor((AppStorage.get<number>('deviceNativeH') ?? 1600) / 2) & ~1);
  private hudTimer: number = -1;
  private areaW: number = 0;
  private areaH: number = 0;
  private padUserOverride: boolean = false;
  private pointerHidden: boolean = false;
  private lastMouseX: number = -1000;
  private lastMouseY: number = -1000;
  private lastMouseMs: number = 0;
  private lastMouseMoveMs: number = 0;
  private mouseLeftTouchId: number = -1;
  private mouseLeftLastX: number = 0;
  private mouseLeftLastY: number = 0;
  private wheelTouchId: number = -1;
  private wheelLastY: number = 0;
  private lastAxisMs: number = 0;
  private realLeftMouseDown: boolean = false;
  private inGameplay: boolean = false;
  private touchMouseMask: number = 0;
  private gyroRegistered: boolean = false;
  private gyroLastTsNs: number = 0;
  private gravX: number = 0;
  private gravY: number = 9.81;
  private gravZ: number = 0;
  private hasGravity: boolean = false;
  private pageVisible: boolean = true;
  private dispRot: number = 0;
  private dispRotLastMs: number = 0;
  @State needsFolder: boolean = false;
  @State folderError: string = '';

  // Virtual left analog thumbstick state (Canvas rendered, multi-touch safe)
  private stickCtx: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));
  private stickTouchId: number = -1;
  private stickNormX: number = 0;
  private stickNormY: number = 0;
  private stickActive: boolean = false;
  private readonly stickSize: number = 156;
  private readonly stickRadius: number = 58;

  aboutToAppear(): void {
    this.loadGyroConfig();
    this.syncGyroRegistration(true);
  }

  onPageShow(): void {
    this.pageVisible = true;
    this.syncGyroRegistration(true);
  }

  onPageHide(): void {
    this.pageVisible = false;
    this.syncGyroRegistration(false);
  }

  aboutToDisappear(): void {
    this.syncGyroRegistration(false);
    if (this.hudTimer >= 0) {
      clearInterval(this.hudTimer);
      this.hudTimer = -1;
    }
    this.applyCursorLock(false);
    rf.stop();
  }

  private gyroConfigPath(): string {
    return this.filesDir + '/rf_gyro.txt';
  }

  private loadGyroConfig(): void {
    if (this.filesDir.length === 0) {
      return;
    }
    try {
      const p: string = this.gyroConfigPath();
      if (fileIo.accessSync(p)) {
        const parts: string[] = fileIo.readTextSync(p).trim().split(/\s+/);
        if (parts.length >= 1) {
          const m: number = Number.parseInt(parts[0], 10);
          if (!Number.isNaN(m) && m >= 0 && m <= 2) {
            this.gyroMode = m;
          }
        }
        if (parts.length >= 2) {
          const s: number = Number.parseFloat(parts[1]);
          if (!Number.isNaN(s) && s >= 0.2 && s <= 4.0) {
            this.gyroSens = Math.round(s * 10) / 10;
          }
        }
        if (parts.length >= 3) {
          this.gyroInvertY = parts[2] === '1';
        }
      }
    } catch (e) { }
  }

  private saveGyroConfig(): void {
    if (this.filesDir.length === 0) {
      return;
    }
    try {
      const f = fileIo.openSync(
        this.gyroConfigPath(),
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      try {
        fileIo.writeSync(f.fd, `${this.gyroMode} ${this.gyroSens.toFixed(1)} ${this.gyroInvertY ? 1 : 0}\n`);
      } finally {
        fileIo.closeSync(f);
      }
    } catch (e) { }
  }

  private onGravData = (data: sensor.GravityResponse): void => {
    this.gravX = data.x;
    this.gravY = data.y;
    this.gravZ = data.z;
    this.hasGravity = true;
  };

  private onGyroData = (data: sensor.GyroscopeResponse): void => {
    const ts: number = data.timestamp;
    if (this.gyroLastTsNs === 0) {
      this.gyroLastTsNs = ts;
      return;
    }
    let dt: number = (ts - this.gyroLastTsNs) * 1e-9;
    this.gyroLastTsNs = ts;
    if (dt < 0.001 || dt > 0.05) {
      dt = Math.max(0.001, Math.min(0.05, dt));
    }

    if (!this.started || this.showControls || !this.inGameplay || this.gyroMode === 0) {
      return;
    }

    const nowMs: number = Date.now();
    if (nowMs - this.dispRotLastMs > 500) {
      this.dispRotLastMs = nowMs;
      try {
        this.dispRot = display.getDefaultDisplaySync().rotation;
      } catch (e) { }
    }

    const rx: number = data.x;
    const ry: number = data.y;
    const rz: number = data.z;
    let sx: number = rx;
    let sy: number = ry;
    let sz: number = rz;
    let gsx: number = this.gravX;
    let gsy: number = this.gravY;
    let gsz: number = this.gravZ;
    // HarmonyOS display.rotation is clockwise (1 = 90° CW, 3 = 270° CW / 90° CCW)
    if (this.dispRot === 1) {
      sx = ry; sy = -rx; sz = rz;
      gsx = this.gravY; gsy = -this.gravX; gsz = this.gravZ;
    } else if (this.dispRot === 2) {
      sx = -rx; sy = -ry; sz = rz;
      gsx = -this.gravX; gsy = -this.gravY; gsz = this.gravZ;
    } else if (this.dispRot === 3) {
      sx = -ry; sy = rx; sz = rz;
      gsx = -this.gravY; gsy = this.gravX; gsz = this.gravZ;
    }

    let ux: number = 0;
    let uy: number = 1;
    let uz: number = 0;
    if (this.hasGravity) {
      const gLen: number = Math.sqrt(gsx * gsx + gsy * gsy + gsz * gsz);
      if (gLen > 1.0) {
        ux = gsx / gLen;
        uy = gsy / gLen;
        uz = gsz / gLen;
      }
    }

    const worldYaw: number = sx * ux + sy * uy + sz * uz;
    const pitchRate: number = sx;

    const dz: number = 0.015;
    let yawClean: number = 0;
    if (worldYaw > dz) {
      yawClean = worldYaw - dz;
    } else if (worldYaw < -dz) {
      yawClean = worldYaw + dz;
    }
    let pitchClean: number = 0;
    if (pitchRate > dz) {
      pitchClean = pitchRate - dz;
    } else if (pitchRate < -dz) {
      pitchClean = pitchRate + dz;
    }

    const dx: number = -yawClean * dt * 650.0 * this.gyroSens;
    const dy: number = -pitchClean * dt * 550.0 * this.gyroSens * (this.gyroInvertY ? -1.0 : 1.0);
    if (dx !== 0 || dy !== 0) {
      rf.gyroDelta(dx, dy, this.gyroMode === 2);
    }
  };

  private syncGyroRegistration(active: boolean): void {
    const want: boolean = active && this.pageVisible && this.gyroMode !== 0;
    if (want && !this.gyroRegistered) {
      this.gyroLastTsNs = 0;
      this.hasGravity = false;
      try {
        sensor.on(sensor.SensorId.GYROSCOPE, this.onGyroData, { interval: 'game' });
        try {
          sensor.on(sensor.SensorId.GRAVITY, this.onGravData, { interval: 'game' });
        } catch (e2) { }
        this.gyroRegistered = true;
      } catch (e) {
        hilog.warn(0x5246, 'RF1', 'Gyro sensor register failed: %{public}s', JSON.stringify(e));
        this.gyroMode = 0;
      }
    } else if (!want && this.gyroRegistered) {
      try {
        sensor.off(sensor.SensorId.GYROSCOPE, this.onGyroData);
      } catch (e) { }
      try {
        sensor.off(sensor.SensorId.GRAVITY, this.onGravData);
      } catch (e) { }
      this.gyroRegistered = false;
      this.gyroLastTsNs = 0;
    }
  }

  onBackPress(): boolean {
    if (this.showControls) {
      this.showControls = false;
      return true;
    }
    if (this.started) {
      // Send ESC to Red Faction (opens pause menu / goes back in menus)
      const winId: number = AppStorage.get<number>('mainWindowId') ?? -1;
      rf.keyEvent(2070, true, winId);
      setTimeout(() => { rf.keyEvent(2070, false, winId); }, 60);
      return true;
    }
    return false;
  }

  private setSystemPointerVisible(visible: boolean): void {
    const wantHidden = !visible;
    if (this.pointerHidden === wantHidden) {
      return;
    }
    this.pointerHidden = wantHidden;
    try {
      pointer.setPointerVisibleSync(visible);
    } catch (e) { }
  }

  private applyCursorLock(lock: boolean): void {
    if (this.cursorLocked === lock) {
      return;
    }
    this.cursorLocked = lock;
    const winId: number = AppStorage.get<number>('mainWindowId') ?? -1;
    try {
      rf.lockCursor(winId, lock);
    } catch (e) { }
    this.setSystemPointerVisible(!lock && (!this.mouseHoverSeen || this.showControls));
    if (lock && this.showGamepad && !this.padUserOverride) {
      this.showGamepad = false;
    }
  }

  private uriConfigPath(): string {
    return this.filesDir + '/rf_dir_uri.txt';
  }

  private hasRfExe(dirPath: string): boolean {
    try {
      return fileIo.accessSync(dirPath + '/RF.exe') || fileIo.accessSync(dirPath + '/rf.exe');
    } catch (e) {
      return false;
    }
  }

  private async activateFolderPermission(uri: string, persist: boolean): Promise<void> {
    const rwPolicy: fileShare.PolicyInfo = {
      uri: uri,
      operationMode: fileShare.OperationMode.READ_MODE | fileShare.OperationMode.WRITE_MODE
    };
    try {
      if (persist) {
        await fileShare.persistPermission([rwPolicy]);
      }
      await fileShare.activatePermission([rwPolicy]);
      hilog.info(0x5246, 'RF1', 'fileShare RW permission active for %{public}s', uri);
    } catch (e) {
      hilog.warn(0x5246, 'RF1', 'fileShare RW permission warning: %{public}s', JSON.stringify(e));
      try {
        const roPolicy: fileShare.PolicyInfo = {
          uri: uri,
          operationMode: fileShare.OperationMode.READ_MODE
        };
        if (persist) {
          await fileShare.persistPermission([roPolicy]);
        }
        await fileShare.activatePermission([roPolicy]);
      } catch (e2) {
        hilog.warn(0x5246, 'RF1', 'fileShare RO fallback warning: %{public}s', JSON.stringify(e2));
      }
    }
  }

  private async loadSavedGameDir(): Promise<string> {
    try {
      const p: string = this.uriConfigPath();
      if (fileIo.accessSync(p)) {
        const uri: string = fileIo.readTextSync(p).trim();
        if (uri.length > 0) {
          await this.activateFolderPermission(uri, false);
          const path: string = new fileUri.FileUri(uri).path;
          if (path.length > 0 && this.hasRfExe(path)) {
            return path;
          }
          hilog.warn(0x5246, 'RF1', 'Saved folder missing RF.exe or inaccessible: %{public}s', path);
        }
      }
    } catch (e) {
      hilog.warn(0x5246, 'RF1', 'loadSavedGameDir failed: %{public}s', JSON.stringify(e));
    }
    return '';
  }

  private bootRuntime(gameDir: string): void {
    this.needsFolder = false;
    this.folderError = '';
    this.gameFolder = gameDir;
    const rc: number = rf.start(this.filesDir, gameDir);
    this.started = rc > 0;
    const winId: number = AppStorage.get<number>('mainWindowId') ?? -1;
    if (winId >= 0) {
      try {
        rf.lockCursor(winId, false);
      } catch (e) { }
    }
    rf.setSens(this.mouseSens, this.lookSens);
    this.refreshModsAndNet();
    this.refreshHud();
    if (this.hudTimer < 0) {
      this.hudTimer = setInterval(() => {
        this.refreshHud();
      }, 100);
    }
  }

  private refreshModsAndNet(): void {
    try {
      this.lanIp = rf.getLanIp();
      this.activeMod = rf.getMod();
      const mRaw: string = rf.listMods().trim();
      this.modList = mRaw.length > 0 ? mRaw.split('\n') : [];
      const lRaw: string = rf.listCustomLevels().trim();
      this.customLevels = lRaw.length > 0 ? lRaw.split('\n') : [];
    } catch (e) { }
  }

  private refreshHud(): void {
    try {
      if (rf.isExited()) {
        if (this.hudTimer >= 0) {
          clearInterval(this.hudTimer);
          this.hudTimer = -1;
        }
        this.applyCursorLock(false);
        this.setSystemPointerVisible(true);
        rf.stop();
        const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
        ctx.terminateSelf();
        return;
      }
      this.status = rf.statusText();
      this.gpu = rf.gpuInfo();
      this.currentFps = rf.fps();
      this.currentRes = rf.getResolution();
      const gp: number = Number(rf.gamepadState());
      if (gp !== this.gamepadState) {
        this.gamepadState = gp;
        if (gp === 2 && this.showGamepad && !this.padUserOverride) {
          this.showGamepad = false;
        }
      }
      const mstate: number = Number(rf.pollCursorLocked()) >>> 0;
      const locked: boolean = (mstate & 1) !== 0;
      const inGame: boolean = (mstate & 2) !== 0;
      const mouseAct: boolean = (mstate & 4) !== 0;
      this.inGameplay = inGame;
      if (mouseAct && !this.mouseHoverSeen) {
        this.mouseHoverSeen = true;
      }
      if (locked !== this.cursorLocked) {
        this.cursorLocked = locked;
        this.setSystemPointerVisible(!locked && (inGame || this.showControls));
      }
      if (!this.padUserOverride) {
        const wantPad: boolean = inGame && !locked && !this.mouseHoverSeen && this.gamepadState !== 2;
        if (wantPad !== this.showGamepad) {
          this.showGamepad = wantPad;
          if (!wantPad) {
            this.stickActive = false;
            this.stickTouchId = -1;
            this.stickNormX = 0;
            this.stickNormY = 0;
            this.touchMouseMask = 0;
            rf.padState(0, 0, 0, 0, 0);
          }
        }
      }
      // Hide OS cursor while locked in gameplay OR while hovering RF's own menu cursor (show on HUD drawer or top-right pills)
      const overTopPills: boolean = !locked && this.areaW > 0 && this.lastMouseX > this.areaW - 350 && this.lastMouseY < 52;
      const showSysPtr: boolean = this.showControls || (!locked && (!this.mouseHoverSeen || overTopPills || (inGame && !locked)));
      this.setSystemPointerVisible(showSysPtr);
    } catch (e) {
    }
  }

  private applyResolution(w: number, h: number): void {
    rf.setResolution(w, h);
    this.currentRes = `${w}x${h}`;
    this.resNotice = `Render FBO set to ${w}x${h} (relaunch for full RF UI rescale)`;
  }

  private async pickGameFolder(): Promise<void> {
    try {
      this.folderError = '';
      const opts = new picker.DocumentSelectOptions();
      opts.selectMode = picker.DocumentSelectMode.FOLDER;
      opts.maxSelectNumber = 1;
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const uris = await new picker.DocumentViewPicker(ctx).select(opts);
      if (!uris || uris.length === 0) {
        return;
      }
      const uri: string = uris[0];
      await this.activateFolderPermission(uri, true);
      const path: string = new fileUri.FileUri(uri).path;
      if (!path || !this.hasRfExe(path)) {
        this.folderError = 'RF.exe not found in selected folder. Please choose Documents/Red Faction.';
        return;
      }
      const f = fileIo.openSync(
        this.uriConfigPath(),
        fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY
      );
      try {
        fileIo.writeSync(f.fd, uri);
      } finally {
        fileIo.closeSync(f);
      }
      if (this.started) {
        this.gameFolder = path;
        this.resNotice = 'Folder saved! Relaunch app to load the new folder.';
      } else {
        this.bootRuntime(path);
      }
    } catch (e) {
      this.folderError = 'Folder selection failed or cancelled.';
      this.status = 'Folder selection failed or cancelled.';
    }
  }

  private dispatchMouseToNative(act: number, btn: number, x: number, y: number, rdx: number, rdy: number, hasRaw: boolean): boolean {
    const winId: number = AppStorage.get<number>('mainWindowId') ?? -1;
    const lockedNow: boolean = Number(
      rf.mouseEvent(act, btn, x, y, rdx, rdy, hasRaw, winId, this.areaW, this.areaH)
    ) !== 0;
    if (lockedNow !== this.cursorLocked) {
      this.cursorLocked = lockedNow;
      if (lockedNow && this.showGamepad && !this.padUserOverride) {
        this.showGamepad = false;
      }
    }
    const overTopPills: boolean = !lockedNow && this.areaW > 0 && x > this.areaW - 350 && y < 52;
    this.setSystemPointerVisible(this.showControls || overTopPills);
    return lockedNow;
  }

  private handleMouseEvent(e: MouseEvent): void {
    if (!this.started || this.showControls) {
      return;
    }
    if (!this.mouseHoverSeen) {
      this.mouseHoverSeen = true;
    }
    const prevX: number = this.lastMouseX;
    const prevY: number = this.lastMouseY;
    this.lastMouseX = e.x;
    this.lastMouseY = e.y;
    this.lastMouseMs = Date.now();
    let act: number = 0;
    if (e.action === MouseAction.Press) {
      act = 1;
    } else if (e.action === MouseAction.Release) {
      act = 2;
    } else if (e.action === MouseAction.Move) {
      act = 3;
      const movedRaw: boolean = (e.rawDeltaX !== undefined && Number(e.rawDeltaX) !== 0) ||
        (e.rawDeltaY !== undefined && Number(e.rawDeltaY) !== 0);
      if (movedRaw || e.x !== prevX || e.y !== prevY) {
        this.lastMouseMoveMs = Date.now();
      }
    } else {
      return;
    }
    // Keep top-right HUD / Pad / Gyro pill buttons clickable when unlocked
    if (!this.cursorLocked && this.areaW > 0 && e.x > this.areaW - 350 && e.y < 52) {
      this.setSystemPointerVisible(true);
      if (act === 1) {
        return;
      }
    }
    let btn: number = 0;
    if (e.button === MouseButton.Left) {
      btn = 1;
      if (act === 1) {
        this.realLeftMouseDown = true;
        this.mouseLeftLastX = e.x;
        this.mouseLeftLastY = e.y;
      } else if (act === 2) {
        this.realLeftMouseDown = false;
      }
    } else if (e.button === MouseButton.Right) {
      btn = 2;
    } else if (e.button === MouseButton.Middle) {
      btn = 3;
    } else if (e.button === MouseButton.Back) {
      btn = 4;
    } else if (e.button === MouseButton.Forward) {
      btn = 5;
    }
    const hasRaw: boolean = e.rawDeltaX !== undefined && e.rawDeltaY !== undefined;
    const rdx: number = hasRaw ? Number(e.rawDeltaX) : 0;
    const rdy: number = hasRaw ? Number(e.rawDeltaY) : 0;
    const lockedNow: boolean = this.dispatchMouseToNative(act, btn, e.x, e.y, rdx, rdy, hasRaw);
    if (lockedNow) {
      e.stopPropagation();
    }
  }

  private handleMouseOverlayTouch(ev: TouchEvent): void {
    if (!this.started || this.showControls) {
      return;
    }
    const pt = ev.changedTouches && ev.changedTouches.length > 0
      ? ev.changedTouches[0]
      : (ev.touches && ev.touches.length > 0 ? ev.touches[0] : null);
    if (!pt) {
      return;
    }
    const tx: number = pt.x;
    const ty: number = pt.y;
    if (ev.type === TouchType.Down) {
      const tool: number = Number(ev.sourceTool);
      const dist: number = Math.hypot(tx - this.lastMouseX, ty - this.lastMouseY);
      const isMouseLeft: boolean =
        ev.source === SourceType.Mouse ||
        ev.sourceTool === SourceTool.MOUSE ||
        tool === 7 ||
        tool === 3 ||
        (this.realLeftMouseDown && this.lastMouseMs > 0 && (Date.now() - this.lastMouseMs) < 300 && dist <= 24);
      if (isMouseLeft) {
        this.mouseLeftTouchId = pt.id;
        this.mouseLeftLastX = tx;
        this.mouseLeftLastY = ty;
        this.lastMouseX = tx;
        this.lastMouseY = ty;
        this.lastMouseMs = Date.now();
        if (!this.realLeftMouseDown) {
          this.dispatchMouseToNative(1, 1, tx, ty, 0, 0, false);
        }
        ev.stopPropagation();
        return;
      }
      if (this.lastMouseMs > 0 && dist <= 14) {
        this.wheelTouchId = pt.id;
        this.wheelLastY = ty;
        ev.stopPropagation();
        return;
      }
      // Real finger touch -> exit mouse mode back to native touch
      this.mouseHoverSeen = false;
      this.mouseLeftTouchId = -1;
      this.wheelTouchId = -1;
      rf.exitMouseMode();
      this.cursorLocked = false;
      this.setSystemPointerVisible(true);
      if (this.inGameplay && !this.padUserOverride && this.gamepadState !== 2) {
        this.showGamepad = true;
      }
    } else if (ev.type === TouchType.Move) {
      if (this.wheelTouchId >= 0 && pt.id === this.wheelTouchId) {
        // Ignore touch-synthesized wheel when real AxisEvent is active
        if ((Date.now() - this.lastAxisMs) > 500) {
          const dy: number = ty - this.wheelLastY;
          if (Math.abs(dy) >= 28) {
            this.wheelLastY = ty;
            rf.wheelEvent(dy > 0 ? 15 : -15, 0);
          }
        }
        ev.stopPropagation();
      } else if (
        (this.mouseLeftTouchId >= 0 && pt.id === this.mouseLeftTouchId) ||
        ev.source === SourceType.Mouse ||
        ev.sourceTool === SourceTool.MOUSE ||
        Number(ev.sourceTool) === 7 ||
        Number(ev.sourceTool) === 3 ||
        this.realLeftMouseDown
      ) {
        const dx: number = tx - this.mouseLeftLastX;
        const dy: number = ty - this.mouseLeftLastY;
        this.mouseLeftLastX = tx;
        this.mouseLeftLastY = ty;
        this.lastMouseX = tx;
        this.lastMouseY = ty;
        this.lastMouseMs = Date.now();
        // Forward mouse-drag movement while button is held (ArkUI routes LMB drag to TouchType.Move)
        if ((Date.now() - this.lastMouseMoveMs) > 16) {
          const hasDelta: boolean = Math.abs(dx) < 350 && Math.abs(dy) < 350 && (dx !== 0 || dy !== 0);
          this.dispatchMouseToNative(3, 0, tx, ty, dx, dy, hasDelta);
        }
        ev.stopPropagation();
      }
    } else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) {
      if (this.wheelTouchId >= 0 && (pt.id === this.wheelTouchId || ev.type === TouchType.Cancel)) {
        this.wheelTouchId = -1;
        ev.stopPropagation();
      }
      if (this.mouseLeftTouchId >= 0 && (pt.id === this.mouseLeftTouchId || ev.type === TouchType.Cancel)) {
        this.mouseLeftTouchId = -1;
        if (!this.realLeftMouseDown) {
          this.dispatchMouseToNative(2, 1, tx, ty, 0, 0, false);
        }
        ev.stopPropagation();
      }
    }
  }

  private handleAxisEvent(e: AxisEvent): void {
    if (!this.started || this.showControls) {
      return;
    }
    if (e.action === AxisAction.END || e.action === AxisAction.CANCEL) {
      return;
    }
    const v: number = e.getVerticalAxisValue();
    const h: number = e.getHorizontalAxisValue();
    if (Math.abs(v) < 0.01 && Math.abs(h) < 0.01) {
      return;
    }
    this.lastAxisMs = Date.now();
    rf.wheelEvent(v, h);
  }

  private drawVirtualStick(): void {
    const c = this.stickCtx;
    const w = c.width;
    const h = c.height;
    if (w <= 0 || h <= 0) {
      return;
    }
    const cx = w * 0.5;
    const cy = h * 0.5;
    const r = this.stickRadius;
    c.clearRect(0, 0, w, h);

    // Outer translucent ring
    c.beginPath();
    c.arc(cx, cy, r, 0, Math.PI * 2);
    c.fillStyle = this.stickActive ? 'rgba(16, 20, 28, 0.45)' : 'rgba(16, 20, 28, 0.30)';
    c.strokeStyle = this.stickActive ? 'rgba(255, 106, 61, 0.85)' : 'rgba(255, 255, 255, 0.45)';
    c.lineWidth = 2;
    c.fill();
    c.stroke();

    // Subtle directional tick dots
    c.fillStyle = 'rgba(255, 255, 255, 0.28)';
    const dirs: number[][] = [[0, -1], [0, 1], [-1, 0], [1, 0]];
    for (let i = 0; i < dirs.length; i++) {
      c.beginPath();
      c.arc(cx + dirs[i][0] * (r - 10), cy + dirs[i][1] * (r - 10), 2.5, 0, Math.PI * 2);
      c.fill();
    }

    // Inner movable thumb knob
    const kx = cx + this.stickNormX * r;
    const ky = cy + this.stickNormY * r;
    c.beginPath();
    c.arc(kx, ky, r * 0.40, 0, Math.PI * 2);
    c.fillStyle = this.stickActive ? 'rgba(255, 106, 61, 0.72)' : 'rgba(255, 255, 255, 0.32)';
    c.strokeStyle = 'rgba(255, 255, 255, 0.75)';
    c.lineWidth = 1.5;
    c.fill();
    c.stroke();
  }

  private handleStickTouch(ev: TouchEvent): void {
    const half = this.stickSize * 0.5;
    const r = this.stickRadius;
    if (ev.type === TouchType.Down) {
      const pt = ev.changedTouches && ev.changedTouches.length > 0 ? ev.changedTouches[0] : ev.touches[0];
      if (!pt) {
        return;
      }
      this.stickTouchId = pt.id;
      this.stickActive = true;
      this.updateStickFromPoint(pt.x - half, pt.y - half, r);
      ev.stopPropagation();
    } else if (ev.type === TouchType.Move) {
      if (this.stickTouchId < 0) {
        return;
      }
      for (let i = 0; i < ev.touches.length; i++) {
        if (ev.touches[i].id === this.stickTouchId) {
          this.updateStickFromPoint(ev.touches[i].x - half, ev.touches[i].y - half, r);
          break;
        }
      }
      ev.stopPropagation();
    } else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) {
      let ended = ev.type === TouchType.Cancel;
      if (!ended && ev.changedTouches) {
        for (let i = 0; i < ev.changedTouches.length; i++) {
          if (ev.changedTouches[i].id === this.stickTouchId) {
            ended = true;
            break;
          }
        }
      }
      if (ended) {
        this.stickTouchId = -1;
        this.stickActive = false;
        this.stickNormX = 0;
        this.stickNormY = 0;
        rf.padState(0, 0, 0, 0, 0);
        this.drawVirtualStick();
      }
      ev.stopPropagation();
    }
  }

  private updateStickFromPoint(dx: number, dy: number, r: number): void {
    let dist = Math.hypot(dx, dy);
    if (dist > r) {
      dx = (dx / dist) * r;
      dy = (dy / dist) * r;
    }
    this.stickNormX = dx / r;
    this.stickNormY = dy / r;
    rf.padState(0, this.stickNormX, this.stickNormY, 0, 0);
    this.drawVirtualStick();
  }

  build() {
    Stack({ alignContent: Alignment.TopEnd }) {
      XComponent({
        id: 'rf1_surface',
        type: XComponentType.SURFACE,
        libraryname: 'rf1'
      })
        .width('100%')
        .height('100%')
        .onLoad(() => {
          this.loadSavedGameDir().then((savedDir: string) => {
            if (savedDir.length > 0) {
              this.bootRuntime(savedDir);
            } else {
              this.needsFolder = true;
              this.setSystemPointerVisible(true);
            }
          });
        })
        .onAxisEvent((e: AxisEvent) => {
          if (!(this.mouseHoverSeen || this.cursorLocked)) {
            this.handleAxisEvent(e);
          }
        })

      if (this.needsFolder && !this.started) {
        Column({ space: 14 }) {
          Text('RED FACTION')
            .fontSize(26)
            .fontWeight(FontWeight.Bold)
            .fontColor('#E52421')

          Text('Select your external Red Faction game folder')
            .fontSize(15)
            .fontWeight(FontWeight.Medium)
            .fontColor('#FFFFFF')

          Text('Expected location: Documents / Red Faction\n(containing RF.exe, *.vpp packs, and savegame/)')
            .fontSize(13)
            .fontColor('#A8B3C2')
            .textAlign(TextAlign.Center)

          if (this.folderError.length > 0) {
            Text(this.folderError)
              .fontSize(12)
              .fontColor('#FF6A5C')
              .textAlign(TextAlign.Center)
          }

          Button('Select Documents/Red Faction')
            .height(42)
            .padding({ left: 22, right: 22 })
            .fontSize(14)
            .fontWeight(FontWeight.Medium)
            .backgroundColor('#B8231D')
            .fontColor('#FFFFFF')
            .borderRadius(8)
            .onClick(() => {
              this.pickGameFolder();
            })
        }
        .padding(28)
        .backgroundColor('#E60A0C10')
        .borderRadius(12)
        .border({ width: 1, color: '#33E52421' })
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
      }

      // Full-screen ArkUI mouse/wheel overlay above XComponent:
      // Transparent when using touch; intercepts mouse clicks/drag/wheel once physical mouse is active.
      if (this.started && !this.showControls) {
        if (this.mouseHoverSeen || this.cursorLocked) {
          Stack()
            .width('100%')
            .height('100%')
            .backgroundColor(Color.Transparent)
            .draggable(false)
            .hitTestBehavior(HitTestMode.Default)
            .onTouch((ev: TouchEvent) => this.handleMouseOverlayTouch(ev))
            .onAxisEvent((e: AxisEvent) => this.handleAxisEvent(e))
        } else {
          Stack()
            .width('100%')
            .height('100%')
            .backgroundColor(Color.Transparent)
            .hitTestBehavior(HitTestMode.Transparent)
        }
      }

      if (this.showControls) {
        Column({ space: 6 }) {
          Text('Red Faction — HarmonyOS ARM64 Static Recomp')
            .fontSize(15)
            .fontWeight(FontWeight.Bold)
            .fontColor('#FF6A3D')

          Text(`Game FPS: ${this.currentFps.toFixed(1)}  |  ${this.currentRes}  |  ${this.gpu}`)
            .fontSize(12)
            .fontColor('#E6EDF3')

          Text(this.status)
            .fontSize(11)
            .fontColor('#B8C4D0')

          Text(
            this.gamepadState === 2
              ? 'Controller: Connected (BT/USB Gamepad)'
              : (this.gamepadState === 1 ? 'Controller: Ready (BT/USB Gamepad)' : 'Controller: Key fallback')
          )
            .fontSize(11)
            .fontColor(this.gamepadState === 2 ? '#66FF88' : '#A0B0C0')

          Text('KBM: Click to lock mouse (Alt / F1 unlocks) • Wheel switches weapon • ` opens console')
            .fontSize(10)
            .fontColor('#8B98A8')

          Row({ space: 6 }) {
            Button('800x600').height(26).fontSize(10)
              .backgroundColor(this.currentRes === '800x600' ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => { this.applyResolution(800, 600); })
            Button('1280x960').height(26).fontSize(10)
              .backgroundColor(this.currentRes === '1280x960' ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => { this.applyResolution(1280, 960); })
            Button('1600x1200').height(26).fontSize(10)
              .backgroundColor(this.currentRes === '1600x1200' ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => { this.applyResolution(1600, 1200); })
            Button(`Native (${this.deviceNativeW}x${this.deviceNativeH})`).height(26).fontSize(10)
              .backgroundColor(this.currentRes === `${this.deviceNativeW}x${this.deviceNativeH}` ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => { this.applyResolution(this.deviceNativeW, this.deviceNativeH); })
            Button(`Native/2 (${this.deviceHalfW}x${this.deviceHalfH})`).height(26).fontSize(10)
              .backgroundColor(this.currentRes === `${this.deviceHalfW}x${this.deviceHalfH}` ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => { this.applyResolution(this.deviceHalfW, this.deviceHalfH); })
          }

          Row({ space: 6 }) {
            Text('Mouse:').fontSize(11).fontColor('#E6EDF3')
            Button('-').width(28).height(24).padding(0).fontSize(12).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.mouseSens = Math.max(0.2, Math.round((this.mouseSens - 0.2) * 10) / 10);
                rf.setSens(this.mouseSens, this.lookSens);
              })
            Text(`${this.mouseSens.toFixed(1)}x`).fontSize(11).fontColor('#FFB86C')
            Button('+').width(28).height(24).padding(0).fontSize(12).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.mouseSens = Math.min(3.0, Math.round((this.mouseSens + 0.2) * 10) / 10);
                rf.setSens(this.mouseSens, this.lookSens);
              })
            Text('Stick/Touch:').fontSize(11).fontColor('#E6EDF3').margin({ left: 8 })
            Button('-').width(28).height(24).padding(0).fontSize(12).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.lookSens = Math.max(0.2, Math.round((this.lookSens - 0.2) * 10) / 10);
                rf.setSens(this.mouseSens, this.lookSens);
              })
            Text(`${this.lookSens.toFixed(1)}x`).fontSize(11).fontColor('#FFB86C')
            Button('+').width(28).height(24).padding(0).fontSize(12).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.lookSens = Math.min(3.0, Math.round((this.lookSens + 0.2) * 10) / 10);
                rf.setSens(this.mouseSens, this.lookSens);
              })
          }

          Row({ space: 6 }) {
            Text('Gyro:').fontSize(11).fontColor('#E6EDF3')
            Button('OFF').height(24).fontSize(10)
              .backgroundColor(this.gyroMode === 0 ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.gyroMode = 0;
                this.saveGyroConfig();
                this.syncGyroRegistration(true);
              })
            Button('ON').height(24).fontSize(10)
              .backgroundColor(this.gyroMode === 1 ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.gyroMode = 1;
                this.saveGyroConfig();
                this.syncGyroRegistration(true);
              })
            Button('ADS/Fire').height(24).fontSize(10)
              .backgroundColor(this.gyroMode === 2 ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.gyroMode = 2;
                this.saveGyroConfig();
                this.syncGyroRegistration(true);
              })
            Text('Sens:').fontSize(11).fontColor('#E6EDF3').margin({ left: 6 })
            Button('-').width(28).height(24).padding(0).fontSize(12).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.gyroSens = Math.max(0.2, Math.round((this.gyroSens - 0.2) * 10) / 10);
                this.saveGyroConfig();
              })
            Text(`${this.gyroSens.toFixed(1)}x`).fontSize(11).fontColor('#FFB86C')
            Button('+').width(28).height(24).padding(0).fontSize(12).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.gyroSens = Math.min(4.0, Math.round((this.gyroSens + 0.2) * 10) / 10);
                this.saveGyroConfig();
              })
            Button('Inv Y').height(24).fontSize(10)
              .backgroundColor(this.gyroInvertY ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.gyroInvertY = !this.gyroInvertY;
                this.saveGyroConfig();
              })
          }

          if (this.resNotice.length > 0) {
            Text(this.resNotice)
              .fontSize(10)
              .fontColor('#FFB86C')
          }

          if (this.gameFolder.length > 0) {
            Text(`Game dir: ${this.gameFolder}  |  LAN IP: ${this.lanIp || 'offline'}`)
              .fontSize(10)
              .fontColor('#8B98A8')
          }

          Row({ space: 6 }) {
            Text('Mod:').fontSize(11).fontColor('#E6EDF3')
            Button('Base')
              .height(24).fontSize(10)
              .backgroundColor(this.activeMod.length === 0 ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                rf.setMod('');
                this.activeMod = '';
                this.resNotice = 'Mod set to Base — reopen app to apply';
              })
            ForEach(this.modList.slice(0, 4), (m: string) => {
              Button(m)
                .height(24).fontSize(10)
                .backgroundColor(this.activeMod === m ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
                .onClick(() => {
                  rf.setMod(m);
                  this.activeMod = m;
                  this.resNotice = `Mod '${m}' selected — reopen app to apply`;
                })
            })
            if (this.modList.length === 0) {
              Text('(put mods in mods/<name>/)').fontSize(10).fontColor('#6E7B8B')
            }
          }

          Row({ space: 6 }) {
            Text('Maps:').fontSize(11).fontColor('#E6EDF3')
            if (this.customLevels.length > 0) {
              ForEach(this.customLevels.slice(0, 4), (lvl: string) => {
                Button(lvl.replace(/\.rfl$/i, ''))
                  .height(24).fontSize(10)
                  .backgroundColor(this.queuedLevel === lvl ? '#B83227' : '#2B3340').fontColor('#FFFFFF')
                  .onClick(() => {
                    rf.setLaunchLevel(lvl);
                    this.queuedLevel = lvl;
                    this.resNotice = `Queued '${lvl}' — reopen app to launch directly`;
                  })
              })
            } else {
              Text('(put .rfl/.vpp in user_maps/single or multi)').fontSize(10).fontColor('#6E7B8B')
            }
          }

          Row({ space: 8 }) {
            Button('QuickSave')
              .height(30).fontSize(11).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                rf.keyEvent(2095, true);
                setTimeout(() => { rf.keyEvent(2095, false); }, 120);
                this.showControls = false;
              })

            Button('QuickLoad')
              .height(30).fontSize(11).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                rf.keyEvent(2098, true);
                setTimeout(() => { rf.keyEvent(2098, false); }, 120);
                this.showControls = false;
              })

            Button('Select RF Folder')
              .height(30).fontSize(11).backgroundColor('#B83227').fontColor('#FFFFFF')
              .onClick(() => {
                this.pickGameFolder();
              })

            Button('Hide HUD')
              .height(30).fontSize(11).backgroundColor('#2B3340').fontColor('#FFFFFF')
              .onClick(() => {
                this.showControls = false;
                if (this.mouseHoverSeen) {
                  this.setSystemPointerVisible(false);
                }
              })
          }
          .margin({ top: 4 })
        }
        .padding(12)
        .margin({ top: 14, right: 14 })
        .backgroundColor('#D810141C')
        .borderRadius(10)
      } else if (this.started) {
        Row({ space: 8 }) {
          Button(this.gyroMode === 1 ? 'Gyro: ON' : (this.gyroMode === 2 ? 'Gyro: ADS' : 'Gyro: OFF'))
            .height(28).fontSize(11)
            .backgroundColor(this.gyroMode !== 0 ? '#A8B83227' : '#8010141C')
            .fontColor('#E6EDF3')
            .onClick(() => {
              this.gyroMode = (this.gyroMode + 1) % 3;
              this.saveGyroConfig();
              this.syncGyroRegistration(true);
            })

          Button(this.showGamepad ? 'Pad: ON' : 'Pad')
            .height(28).fontSize(11)
            .backgroundColor(this.showGamepad ? '#A8B83227' : '#8010141C')
            .fontColor('#E6EDF3')
            .onClick(() => {
              this.padUserOverride = true;
              this.showGamepad = !this.showGamepad;
              if (!this.showGamepad) {
                this.stickActive = false;
                this.stickNormX = 0;
                this.stickNormY = 0;
                rf.padState(0, 0, 0, 0, 0);
              }
            })

          Button(`HUD | ${this.currentFps.toFixed(0)} FPS | ${this.currentRes}`)
            .height(28).fontSize(11)
            .backgroundColor('#8010141C')
            .fontColor('#E6EDF3')
            .onClick(() => {
              if (this.cursorLocked) {
                this.applyCursorLock(false);
              }
              this.setSystemPointerVisible(true);
              this.refreshModsAndNet();
              this.showControls = true;
            })
        }
        .margin({ top: 10, right: 12 })
      }

      if (this.showGamepad) {
        // 1. Bottom-left: Virtual Analog Movement Stick (clean, no left FIRE button)
        Canvas(this.stickCtx)
          .width(this.stickSize)
          .height(this.stickSize)
          .position({ left: 24, bottom: 22 })
          .hitTestBehavior(HitTestMode.Block)
          .onReady(() => this.drawVirtualStick())
          .onAreaChange(() => this.drawVirtualStick())
          .onTouch((ev: TouchEvent) => this.handleStickTouch(ev))

        // 2. Top-center utility pills: ESC & LOG (keeps top-left health HUD & top-right ammo HUD clear)
        Row({ space: 6 }) {
          Button('ESC')
            .width(46).height(30).padding(0).fontSize(11)
            .backgroundColor('#8610141C').fontColor('#FFB86C').borderRadius(8)
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.keyEvent(2070, true);
              else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) rf.keyEvent(2070, false);
              ev.stopPropagation();
            })
          Button('LOG')
            .width(46).height(30).padding(0).fontSize(11)
            .backgroundColor('#8610141C').fontColor('#E6EDF3').borderRadius(8)
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.keyEvent(2029, true);
              else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) rf.keyEvent(2029, false);
              ev.stopPropagation();
            })
        }
        .position({ left: '50%', top: 10 })
        .translate({ x: '-50%' })

        // 3. Top-right below bullets/ammo HUD: RLD, USE, ALT with generous spacing
        Row({ space: 14 }) {
          Button('RLD')
            .width(48).height(48).padding(0).fontSize(10)
            .backgroundColor('#7610141C').fontColor('#E6EDF3')
            .border({ width: 1, color: '#6AE6EDF3', radius: 24 })
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.keyEvent(2034, true);
              else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) rf.keyEvent(2034, false);
              ev.stopPropagation();
            })
          Button('USE')
            .width(48).height(48).padding(0).fontSize(10).fontWeight(FontWeight.Bold)
            .backgroundColor('#7610141C').fontColor('#C8FACC')
            .border({ width: 1, color: '#9066FF88', radius: 24 })
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.keyEvent(2021, true);
              else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) rf.keyEvent(2021, false);
              ev.stopPropagation();
            })
          Button('ALT')
            .width(48).height(48).padding(0).fontSize(11).fontWeight(FontWeight.Bold)
            .backgroundColor('#7610141C').fontColor('#FFB86C')
            .border({ width: 1, color: '#90FFB86C', radius: 24 })
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) {
                this.touchMouseMask |= 2;
                rf.mouseDelta(0, 0, this.touchMouseMask);
              } else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) {
                this.touchMouseMask &= ~2;
                rf.mouseDelta(0, 0, this.touchMouseMask);
              }
              ev.stopPropagation();
            })
        }
        .position({ right: 18, top: '21%' })

        // 4. Bottom-center compact weapon switcher bar (PUBG / CODM style)
        Row({ space: 6 }) {
          Button('◀')
            .width(38).height(32).padding(0).fontSize(11)
            .backgroundColor('#7E10141C').fontColor('#E6EDF3').borderRadius(8)
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.wheelEvent(-20, 0);
              ev.stopPropagation();
            })
          Button('WEAP ▶')
            .width(66).height(32).padding(0).fontSize(11)
            .backgroundColor('#7E10141C').fontColor('#E6EDF3').borderRadius(8)
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.wheelEvent(20, 0);
              ev.stopPropagation();
            })
          Button('HOLST')
            .width(54).height(32).padding(0).fontSize(11)
            .backgroundColor('#7E10141C').fontColor('#B8C4D0').borderRadius(8)
            .hitTestBehavior(HitTestMode.Block)
            .onTouch((ev: TouchEvent) => {
              if (ev.type === TouchType.Down) rf.keyEvent(2024, true);
              else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) rf.keyEvent(2024, false);
              ev.stopPropagation();
            })
        }
        .position({ left: '50%', bottom: 14 })
        .translate({ x: '-50%' })

        // 5. Bottom-right combat cluster: FIRE, JUMP, CRCH with wide ergonomic spacing
        // Primary FIRE (74vp crimson circle)
        Button('FIRE')
          .width(74).height(74).padding(0).fontSize(13).fontWeight(FontWeight.Bold)
          .backgroundColor('#A5B83227').fontColor('#FFFFFF')
          .border({ width: 1.5, color: '#B4FFB4A5', radius: 37 })
          .position({ right: 26, bottom: 54 })
          .hitTestBehavior(HitTestMode.Block)
          .onTouch((ev: TouchEvent) => {
            if (ev.type === TouchType.Down) {
              this.touchMouseMask |= 1;
              rf.mouseDelta(0, 0, this.touchMouseMask);
            } else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) {
              this.touchMouseMask &= ~1;
              rf.mouseDelta(0, 0, this.touchMouseMask);
            }
            ev.stopPropagation();
          })

        // JUMP (56vp circle well above FIRE — 42vp open gap)
        Button('JUMP')
          .width(56).height(56).padding(0).fontSize(11).fontWeight(FontWeight.Bold)
          .backgroundColor('#7610141C').fontColor('#FFFFFF')
          .border({ width: 1, color: '#6AE6EDF3', radius: 28 })
          .position({ right: 28, bottom: 170 })
          .hitTestBehavior(HitTestMode.Block)
          .onTouch((ev: TouchEvent) => {
            if (ev.type === TouchType.Down) rf.keyEvent(2050, true);
            else if (ev.type === TouchType.Up || ev.type === TouchType.Cancel) rf.keyEvent(2050, false);
            ev.stopPropagation();
          })

        // CRCH (54vp toggle circle well to the left of FIRE — 42vp open gap)
        Button('CRCH')
          .width(54).height(54).padding(0).fontSize(10)
          .backgroundColor(this.isCrouching ? '#B8B83227' : '#7610141C').fontColor('#FFFFFF')
          .border({ width: 1, color: this.isCrouching ? '#B4FFB4A5' : '#6AE6EDF3', radius: 27 })
          .position({ right: 142, bottom: 50 })
          .hitTestBehavior(HitTestMode.Block)
          .onTouch((ev: TouchEvent) => {
            if (ev.type === TouchType.Down) {
              this.isCrouching = !this.isCrouching;
              rf.keyEvent(2019, this.isCrouching);
            }
            ev.stopPropagation();
          })
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor('#000000')
    .focusable(true)
    .defaultFocus(true)
    .onKeyEvent((ev: KeyEvent) => {
      if (!this.started) {
        return;
      }
      if (ev.type !== KeyType.Down && ev.type !== KeyType.Up) {
        return;
      }
      const winId: number = AppStorage.get<number>('mainWindowId') ?? -1;
      const handled: number = Number(rf.keyEvent(ev.keyCode, ev.type === KeyType.Down, winId));
      const mstate: number = Number(rf.pollCursorLocked()) >>> 0;
      const lockedNow: boolean = (mstate & 1) !== 0;
      const inGame: boolean = (mstate & 2) !== 0;
      if (lockedNow !== this.cursorLocked) {
        this.cursorLocked = lockedNow;
        this.setSystemPointerVisible(!lockedNow && (inGame || this.showControls));
      }
      if (handled !== 0) {
        ev.stopPropagation();
      }
    })
    .onMouse((e: MouseEvent) => this.handleMouseEvent(e))
    .onAxisEvent((e: AxisEvent) => this.handleAxisEvent(e))
    .onAreaChange((_oldVal: Area, newVal: Area) => {
      this.areaW = Number(newVal.width);
      this.areaH = Number(newVal.height);
    })
  }
}
