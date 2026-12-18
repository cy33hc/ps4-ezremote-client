/**
 * Resumable browser-side downloads.
 *
 * A download streams through fetch() and can pick up where it left off after
 * a failure: the console answers Range requests, so a retry asks for the tail
 * that has not arrived yet. Where the File System Access API exists
 * (Chrome/Edge) the bytes are streamed straight into the file the user chose,
 * which keeps huge downloads out of memory and lets an interrupted download
 * continue even after the page is reloaded — the file handle and the byte
 * offset are remembered in IndexedDB. Everywhere else the chunks are held in
 * memory (up to MEMORY_DOWNLOAD_CAP) and handed to the browser as one Blob.
 */

declare global {
  interface FileSystemHandle {
    queryPermission(descriptor?: { mode?: "read" | "readwrite" }): Promise<PermissionState>;
    requestPermission(descriptor?: { mode?: "read" | "readwrite" }): Promise<PermissionState>;
  }

  interface Window {
    showSaveFilePicker?(options?: { suggestedName?: string }): Promise<FileSystemFileHandle>;
  }
}

export type DownloadState = "running" | "done" | "failed" | "cancelled";

export interface DownloadTask {
  id: string;
  url: string;
  filename: string;
  /** Total bytes; 0 until known (from the caller or the response headers). */
  size: number;
  loaded: number;
  state: DownloadState;
  /** Transient notice, e.g. a retry countdown; empty when none. */
  message: string;
  error: string;
  /** Smoothed transfer rate in bytes/sec; 0 until samples arrive. */
  speed: number;
}

/** A download interrupted in an earlier session, offered for resume. */
export interface PersistedDownload {
  id: string;
  url: string;
  filename: string;
  size: number;
  loaded: number;
}

/**
 * Files above this size are not buffered in memory on browsers without the
 * File System Access API; they fall back to the browser's own download
 * manager, which cannot be resumed from the page.
 */
export const MEMORY_DOWNLOAD_CAP = 1024 * 1024 * 1024;

interface TaskInternal extends DownloadTask {
  mode: "fs" | "memory";
  handle: FileSystemFileHandle | null;
  abort: AbortController | null;
  cancelled: boolean;
  /** In-memory chunks (memory mode only). */
  chunks: Uint8Array[] | null;
  /** IndexedDB key; equals the task id unless resumed from a record. */
  recordId: string | null;
  lastSampleAt: number;
  lastSampleLoaded: number;
  lastPersistAt: number;
}

interface PersistedRecord {
  id: string;
  url: string;
  filename: string;
  size: number;
  loaded: number;
  handle: FileSystemFileHandle | null;
}

/** Thrown internally to unwind a download the user cancelled. */
class CancelSignal extends Error {}

/** Thrown when retrying cannot help (e.g. the session expired). */
class NoRetryError extends Error {}

const tasks = new Map<string, TaskInternal>();
let resumableCache: PersistedDownload[] = [];
let listener: (() => void) | null = null;
let emitQueued = false;
let retries = 3;
let idSeq = 0;

/** Finished tasks kept for the dialog before they are cleared. */
const HISTORY_LIMIT = 30;

const DB_NAME = "ezremote-downloads";
const STORE = "downloads";

// ---------------------------------------------------------------------------
// public API
// ---------------------------------------------------------------------------

/** Sets the extra attempts after the first for a failing download. */
export function configureDownloads(options: { retries?: number }): void {
  if (typeof options.retries === "number" && options.retries >= 0) {
    retries = Math.min(options.retries, 20);
  }
}

/** True when downloads can stream straight to a file the user picks. */
export function supportsDirectWrite(): boolean {
  return typeof window.showSaveFilePicker === "function";
}

export function subscribeDownloads(fn: () => void): () => void {
  listener = fn;
  return () => {
    if (listener === fn) listener = null;
  };
}

export function snapshotDownloads(): DownloadTask[] {
  return Array.from(tasks.values()).map(publicView);
}

export function resumableDownloads(): PersistedDownload[] {
  return resumableCache;
}

/**
 * Starts a download. In direct-write mode the save picker must open inside
 * the user gesture that triggered the call, so nothing may be awaited before
 * it. Returns the task id, or null when the picker could not be opened.
 */
export function startDownload(url: string, filename: string, size: number): string | null {
  if (!supportsDirectWrite()) {
    const task = createTask(url, filename, size, "memory");
    void runMemory(task);
    return task.id;
  }

  let picker: Promise<FileSystemFileHandle>;
  try {
    picker = window.showSaveFilePicker!({ suggestedName: filename });
  } catch {
    return null;
  }

  const task = createTask(url, filename, size, "fs");
  picker
    .then((handle) => {
      task.handle = handle;
      void runFs(task);
    })
    .catch(() => {
      // The user closed the save dialog without choosing a location.
      task.state = "cancelled";
      task.message = "";
      emit();
    });
  return task.id;
}

/** Stops a running download; the partial file stays for a later resume. */
export function cancelDownload(id: string): void {
  const task = tasks.get(id);
  if (!task || task.state !== "running") return;
  task.cancelled = true;
  task.state = "cancelled";
  task.message = "";
  task.abort?.abort();
  if (task.mode === "fs") void persistTask(task);
  emit();
}

/**
 * Continues a failed or cancelled download in place. Direct-write tasks keep
 * their file handle, memory tasks keep the chunks that already arrived.
 */
export function resumeDownload(id: string): boolean {
  const task = tasks.get(id);
  if (!task || task.state === "running" || task.state === "done") return false;

  task.cancelled = false;
  task.abort = new AbortController();
  task.state = "running";
  task.error = "";
  task.message = "";
  task.lastSampleAt = 0;
  task.lastSampleLoaded = task.loaded;
  emit();

  if (task.mode === "fs") {
    if (task.handle === null) {
      task.state = "failed";
      task.error = "Cannot reopen the file";
      emit();
      return false;
    }
    void runFs(task);
  } else {
    void runMemory(task);
  }
  return true;
}

/**
 * Resumes a download interrupted in an earlier session. The handle was stored
 * in IndexedDB, but writing needs permission again — the click that calls this
 * provides the user gesture for the prompt.
 */
export async function resumePersistedDownload(id: string): Promise<string | null> {
  let record: PersistedRecord | undefined;
  try {
    record = await idbGet(id);
  } catch {
    record = undefined;
  }
  if (!record || record.handle === null) {
    throw new Error("This download cannot be resumed");
  }

  const handle = record.handle;
  try {
    const permission = await handle.queryPermission({ mode: "readwrite" });
    if (permission !== "granted") {
      const requested = await handle.requestPermission({ mode: "readwrite" });
      if (requested !== "granted") throw new Error("Permission to write the file was declined");
    }
  } catch (error) {
    throw error instanceof Error ? error : new Error("Cannot reopen the file");
  }

  const task = createTask(record.url, record.filename, record.size, "fs");
  task.loaded = record.loaded;
  task.handle = handle;
  task.recordId = record.id;
  // The live task takes over; the stored row would only duplicate it.
  resumableCache = resumableCache.filter((item) => item.id !== record.id);
  void runFs(task);
  return task.id;
}

/** Drops a stored record without resuming it. */
export async function removePersistedDownload(id: string): Promise<void> {
  try {
    await idbDelete(id);
  } catch {
    // The record is gone anyway if the store could not be reached.
  }
  resumableCache = resumableCache.filter((item) => item.id !== id);
  emit();
}

/** Removes finished tasks from the dialog. */
export function clearFinishedDownloads(): void {
  for (const [id, task] of tasks) {
    if (task.state !== "running") tasks.delete(id);
  }
  emit();
}

/**
 * Drops one finished task. A direct-write task that has a stored record loses
 * it too, so the download does not reappear as "interrupted earlier".
 */
export function removeDownload(id: string): void {
  const task = tasks.get(id);
  if (!task || task.state === "running") return;
  tasks.delete(id);
  if (task.mode === "fs") void removeRecord(task.recordId ?? task.id);
  emit();
}

/** Loads the records of downloads interrupted in earlier sessions. */
export async function loadResumableDownloads(): Promise<PersistedDownload[]> {
  try {
    const records = await idbAll();
    resumableCache = records
      .filter((record) => record.handle !== null)
      .map((record) => ({
        id: record.id,
        url: record.url,
        filename: record.filename,
        size: record.size,
        loaded: record.loaded,
      }))
      .sort((a, b) => b.loaded - a.loaded);
  } catch {
    resumableCache = [];
  }
  emit();
  return resumableCache;
}

// ---------------------------------------------------------------------------
// task plumbing
// ---------------------------------------------------------------------------

function publicView(task: TaskInternal): DownloadTask {
  return {
    id: task.id,
    url: task.url,
    filename: task.filename,
    size: task.size,
    loaded: task.loaded,
    state: task.state,
    message: task.message,
    error: task.error,
    speed: task.speed,
  };
}

function createTask(url: string, filename: string, size: number, mode: "fs" | "memory"): TaskInternal {
  const task: TaskInternal = {
    id: `dl-${++idSeq}-${Date.now()}`,
    url,
    filename,
    size,
    loaded: 0,
    state: "running",
    message: "",
    error: "",
    speed: 0,
    mode,
    handle: null,
    abort: new AbortController(),
    cancelled: false,
    chunks: mode === "memory" ? [] : null,
    recordId: null,
    lastSampleAt: 0,
    lastSampleLoaded: 0,
    lastPersistAt: 0,
  };
  tasks.set(task.id, task);
  trimHistory();
  emit();
  return task;
}

function trimHistory(): void {
  if (tasks.size <= HISTORY_LIMIT) return;
  for (const [id, task] of tasks) {
    if (tasks.size <= HISTORY_LIMIT) break;
    if (task.state !== "running") tasks.delete(id);
  }
}

/** Coalesces bursts of progress updates into ~10 notifications per second. */
function emit(): void {
  if (listener === null || emitQueued) return;
  emitQueued = true;
  window.setTimeout(() => {
    emitQueued = false;
    if (listener !== null) listener();
  }, 100);
}

function sampleProgress(task: TaskInternal): void {
  const now = Date.now();
  if (task.lastSampleAt === 0) {
    task.lastSampleAt = now;
    task.lastSampleLoaded = task.loaded;
  } else {
    const elapsed = (now - task.lastSampleAt) / 1000;
    if (elapsed >= 0.5) {
      const instant = (task.loaded - task.lastSampleLoaded) / elapsed;
      task.speed = task.speed > 0 ? task.speed * 0.6 + instant * 0.4 : instant;
      task.lastSampleAt = now;
      task.lastSampleLoaded = task.loaded;
    }
  }

  // Keep the stored offset fresh enough that a crash loses little progress.
  if (task.mode === "fs" && now - task.lastPersistAt > 15_000) {
    task.lastPersistAt = now;
    void persistTask(task);
  }

  emit();
}

function sleep(ms: number, task: TaskInternal): Promise<void> {
  return new Promise((resolve) => {
    const timer = window.setTimeout(resolve, ms);
    task.abort?.signal.addEventListener(
      "abort",
      () => {
        window.clearTimeout(timer);
        resolve();
      },
      { once: true },
    );
  });
}

function closeWritable(writable: FileSystemWritableFileStream): Promise<void> {
  return writable.close().catch(() => undefined);
}

// ---------------------------------------------------------------------------
// direct-write (File System Access API) path
// ---------------------------------------------------------------------------

async function runFs(task: TaskInternal): Promise<void> {
  const handle = task.handle;
  if (handle === null) return;

  let attempt = 0;
  for (;;) {
    if (task.cancelled) return;
    task.state = "running";
    task.error = "";
    task.message = attempt > 0 ? `Retrying (${attempt}/${retries})…` : "";
    emit();

    try {
      await streamToFile(task, handle);
      return;
    } catch (error) {
      if (task.cancelled) return;
      if (error instanceof NoRetryError) {
        task.state = "failed";
        task.message = "";
        task.error = error.message;
        void persistTask(task);
        emit();
        return;
      }
      if (attempt >= retries) {
        task.state = "failed";
        task.message = "";
        task.error = error instanceof Error ? error.message : "Download failed";
        void persistTask(task);
        emit();
        return;
      }
      attempt += 1;
      await sleep(Math.min(500 * attempt, 4000), task);
    }
  }
}

async function streamToFile(task: TaskInternal, handle: FileSystemFileHandle): Promise<void> {
  let writable: FileSystemWritableFileStream;
  try {
    // Resuming keeps the bytes already on disk and continues where they end;
    // a fresh download starts from an empty file.
    writable =
      task.loaded > 0
        ? await handle.createWritable({ keepExistingData: true })
        : await handle.createWritable();
    if (task.loaded > 0) await writable.seek(task.loaded);
  } catch {
    throw new Error("Cannot write to the selected file");
  }

  const headers: Record<string, string> = {};
  if (task.loaded > 0) headers.Range = `bytes=${task.loaded}-`;

  let response: Response;
  try {
    response = await fetch(task.url, { headers, signal: task.abort?.signal });
  } catch {
    await closeWritable(writable);
    if (task.cancelled) throw new CancelSignal();
    throw new Error("Cannot reach the console");
  }

  if (response.status === 401) {
    window.dispatchEvent(new Event("ezremote:unauthorized"));
    await closeWritable(writable);
    throw new NoRetryError("Session expired");
  }
  if (!response.ok) {
    await closeWritable(writable);
    throw new Error(`Download failed (HTTP ${response.status})`);
  }
  if (task.loaded > 0 && response.status !== 206) {
    // The console ignored the range and is sending the whole file again.
    await closeWritable(writable);
    task.loaded = 0;
    return streamToFile(task, handle);
  }

  if (task.size === 0) {
    const contentRange = response.headers.get("Content-Range");
    const match = contentRange?.match(/\/(\d+)\s*$/);
    if (match) {
      task.size = Number(match[1]);
    } else {
      const length = response.headers.get("Content-Length");
      if (length && response.status === 200) task.size = task.loaded + Number(length);
    }
  }

  if (!response.body) {
    await closeWritable(writable);
    throw new Error("The console sent an empty response");
  }

  const reader = response.body.getReader();
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (value) {
        await writable.write(value as unknown as FileSystemWriteChunkType);
        task.loaded += value.byteLength;
        sampleProgress(task);
      }
    }
  } catch {
    await closeWritable(writable);
    if (task.cancelled) throw new CancelSignal();
    // The stream ended early; a retry resumes from the bytes on disk.
    throw new Error("Connection closed early");
  }

  await closeWritable(writable);
  if (task.cancelled) throw new CancelSignal();

  if (task.size > 0 && task.loaded < task.size) {
    throw new Error("Connection closed early");
  }

  task.state = "done";
  task.message = "";
  task.speed = 0;
  void removeRecord(task.recordId ?? task.id);
  emit();
}

// ---------------------------------------------------------------------------
// in-memory path (browsers without the File System Access API)
// ---------------------------------------------------------------------------

async function runMemory(task: TaskInternal): Promise<void> {
  let attempt = 0;
  for (;;) {
    if (task.cancelled) return;
    task.state = "running";
    task.error = "";
    task.message = attempt > 0 ? `Retrying (${attempt}/${retries})…` : "";
    emit();

    try {
      await streamToMemory(task);
      return;
    } catch (error) {
      if (task.cancelled) return;
      if (error instanceof NoRetryError) {
        task.state = "failed";
        task.message = "";
        task.error = error.message;
        emit();
        return;
      }
      if (attempt >= retries) {
        task.state = "failed";
        task.message = "";
        task.error = error instanceof Error ? error.message : "Download failed";
        emit();
        return;
      }
      attempt += 1;
      await sleep(Math.min(500 * attempt, 4000), task);
    }
  }
}

async function streamToMemory(task: TaskInternal): Promise<void> {
  const headers: Record<string, string> = {};
  if (task.loaded > 0) headers.Range = `bytes=${task.loaded}-`;

  let response: Response;
  try {
    response = await fetch(task.url, { headers, signal: task.abort?.signal });
  } catch {
    if (task.cancelled) throw new CancelSignal();
    throw new Error("Cannot reach the console");
  }

  if (response.status === 401) {
    window.dispatchEvent(new Event("ezremote:unauthorized"));
    throw new NoRetryError("Session expired");
  }
  if (!response.ok) {
    throw new Error(`Download failed (HTTP ${response.status})`);
  }
  if (task.loaded > 0 && response.status !== 206) {
    // The console ignored the range: keep the whole response as the new file.
    task.chunks = [];
    task.loaded = 0;
  }

  if (task.size === 0) {
    const length = response.headers.get("Content-Length");
    if (length) task.size = task.loaded + Number(length);
  }

  if (!response.body) throw new Error("The console sent an empty response");

  const reader = response.body.getReader();
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (value) {
        task.chunks?.push(value);
        task.loaded += value.byteLength;
        sampleProgress(task);
      }
    }
  } catch {
    if (task.cancelled) throw new CancelSignal();
    throw new Error("Connection closed early");
  }

  if (task.cancelled) throw new CancelSignal();
  if (task.size > 0 && task.loaded < task.size) {
    // Keep what arrived so a retry can resume from it.
    throw new Error("Connection closed early");
  }

  const blob = new Blob((task.chunks ?? []) as BlobPart[], { type: "application/octet-stream" });
  task.chunks = null;

  const objectUrl = URL.createObjectURL(blob);
  const anchor = document.createElement("a");
  anchor.href = objectUrl;
  anchor.rel = "noopener";
  anchor.download = task.filename;
  document.body.appendChild(anchor);
  anchor.click();
  anchor.remove();
  window.setTimeout(() => URL.revokeObjectURL(objectUrl), 30_000);

  task.state = "done";
  task.message = "";
  task.speed = 0;
  emit();
}

// ---------------------------------------------------------------------------
// IndexedDB persistence (direct-write tasks only)
// ---------------------------------------------------------------------------

function openDb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const request = indexedDB.open(DB_NAME, 1);
    request.onupgradeneeded = () => {
      if (!request.result.objectStoreNames.contains(STORE)) {
        request.result.createObjectStore(STORE, { keyPath: "id" });
      }
    };
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
}

function idbPut(record: PersistedRecord): Promise<void> {
  return openDb().then(
    (db) =>
      new Promise<void>((resolve, reject) => {
        const transaction = db.transaction(STORE, "readwrite");
        transaction.objectStore(STORE).put(record);
        transaction.oncomplete = () => {
          db.close();
          resolve();
        };
        transaction.onerror = () => {
          db.close();
          reject(transaction.error);
        };
      }),
  );
}

function idbGet(id: string): Promise<PersistedRecord | undefined> {
  return openDb().then(
    (db) =>
      new Promise<PersistedRecord | undefined>((resolve, reject) => {
        const request = db.transaction(STORE, "readonly").objectStore(STORE).get(id);
        request.onsuccess = () => {
          db.close();
          resolve(request.result as PersistedRecord | undefined);
        };
        request.onerror = () => {
          db.close();
          reject(request.error);
        };
      }),
  );
}

function idbAll(): Promise<PersistedRecord[]> {
  return openDb().then(
    (db) =>
      new Promise<PersistedRecord[]>((resolve, reject) => {
        const request = db.transaction(STORE, "readonly").objectStore(STORE).getAll();
        request.onsuccess = () => {
          db.close();
          resolve((request.result as PersistedRecord[]) ?? []);
        };
        request.onerror = () => {
          db.close();
          reject(request.error);
        };
      }),
  );
}

function idbDelete(id: string): Promise<void> {
  return openDb().then(
    (db) =>
      new Promise<void>((resolve, reject) => {
        const transaction = db.transaction(STORE, "readwrite");
        transaction.objectStore(STORE).delete(id);
        transaction.oncomplete = () => {
          db.close();
          resolve();
        };
        transaction.onerror = () => {
          db.close();
          reject(transaction.error);
        };
      }),
  );
}

function persistTask(task: TaskInternal): Promise<void> {
  if (task.mode !== "fs" || task.handle === null) return Promise.resolve();
  const id = task.recordId ?? task.id;
  task.recordId = id;
  return idbPut({
    id,
    url: task.url,
    filename: task.filename,
    size: task.size,
    loaded: task.loaded,
    handle: task.handle,
  }).catch(() => undefined);
}

function removeRecord(id: string): Promise<void> {
  resumableCache = resumableCache.filter((item) => item.id !== id);
  return idbDelete(id).catch(() => undefined);
}