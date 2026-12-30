export const start: (filesDir: string, gameDir: string) => number;
export const stop: () => void;
export const focus: (ev: number) => void;
export const displaySize: (w: number, h: number) => void;
export const refresh: (hz: number) => void;
export const statusText: () => string;
export const gpuInfo: () => string;
export const isExited: () => boolean;
export const fps: () => number;
export const setResolution: (w: number, h: number) => void;
export const getResolution: () => string;
export const keyEvent: (code: number, down: boolean, winId?: number) => number;
export const mouseEvent: (
  act: number,
  btn: number,
  x: number,
  y: number,
  rawDx: number,
  rawDy: number,
  hasRaw: boolean,
  winId: number,
  areaW: number,
  areaH: number
) => number;
export const wheelEvent: (v: number, h: number) => void;
export const lockCursor: (winId: number, lock: boolean) => number;
export const pollCursorLocked: () => number;
export const exitMouseMode: () => void;
export const gamepadState: () => number;
export const setSens: (mouseSens: number, lookSens: number) => void;
export const mouseDelta: (dx: number, dy: number, buttons: number) => void;
export const gyroDelta: (dx: number, dy: number, adsOnly?: boolean) => void;
export const padState: (buttons: number, lx: number, ly: number, rx: number, ry: number) => void;
export const listMods: () => string;
export const getMod: () => string;
export const setMod: (name: string) => void;
export const listCustomLevels: () => string;
export const setLaunchLevel: (level: string) => void;
export const getLanIp: () => string;
