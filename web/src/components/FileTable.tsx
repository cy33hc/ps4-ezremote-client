import { useCallback, useEffect, useRef, useState } from "react";
import type { MouseEvent as ReactMouseEvent, PointerEvent as ReactPointerEvent } from "react";

import type { DirEntry } from "../api/client";
import { controllerModeEnabled } from "../lib/controller";
import { formatDate, formatSize, isArchive, isPackage } from "../lib/format";
import { t } from "../i18n";
import { Icon } from "./Icon";
import type { IconName } from "./Icon";

/** How long a touch or pen must rest on a row before its context menu opens. */
const LONG_PRESS_MS = 500;
/** Movement beyond this many pixels aborts the long-press (a scroll, not a press). */
const LONG_PRESS_SLOP = 12;
const CLICK_SUPPRESS_MS = 800;
/** Two touch taps on the same row within this window open it (double-tap). */
const DOUBLE_TAP_MS = 350;

export type SortKey = "name" | "size" | "date";
export type SortDir = "asc" | "desc";

export interface Sort {
  key: SortKey;
  dir: SortDir;
}

/** Where a context menu was requested, from a mouse event or a touch long-press. */
export interface ContextPoint {
  clientX: number;
  clientY: number;
  /** True when the request came from touch or pen rather than a mouse. */
  touch?: boolean;
  /** Keep an existing multi-selection instead of selecting the clicked row. */
  preserveSelection?: boolean;
}

interface FileTableProps {
  entries: DirEntry[];
  selected: Set<string>;
  loading: boolean;
  sort: Sort;
  onSort: (key: SortKey) => void;
  onToggle: (name: string, additive: boolean) => void;
  onToggleAll: () => void;
  onOpen: (entry: DirEntry) => void;
  onContext?: (entry: DirEntry | null, point: ContextPoint) => void;
  /** When set, rows become draggable and call this on drag start. */
  onRowDragStart?: (entry: DirEntry, event: React.DragEvent) => void;
}

/**
 * Some browsers deliver a long-press contextmenu as a plain MouseEvent, so the
 * pointer type may only be visible on the preceding pointerdown.
 */
function isTouchContextRequest(event: ReactMouseEvent): boolean {
  const native = event.nativeEvent as Partial<PointerEvent> & {
    sourceCapabilities?: { firesTouchEvents?: boolean } | null;
  };
  if (typeof native.pointerType === "string") return native.pointerType !== "mouse";
  return Boolean(native.sourceCapabilities?.firesTouchEvents);
}

function entryIcon(entry: DirEntry): IconName {
  if (entry.type === "dir") return "folder";
  if (isPackage(entry.name)) return "package";
  if (isArchive(entry.name)) return "archive";
  return "file";
}

function SortButton({
  label,
  column,
  sort,
  onSort,
  className,
}: {
  label: string;
  column: SortKey;
  sort: Sort;
  onSort: (key: SortKey) => void;
  className?: string;
}) {
  const active = sort.key === column;
  return (
    <button
      type="button"
      onClick={() => onSort(column)}
      className={`flex items-center gap-1 transition hover:text-mist-100 ${active ? "text-mist-100" : "text-mist-500"} ${className ?? ""}`}
    >
      {t(label)}
      {active ? <Icon name={sort.dir === "asc" ? "sortAsc" : "sortDesc"} size={13} /> : null}
    </button>
  );
}

export function FileTable({
  onRowDragStart, entries, selected, loading, sort, onSort, onToggle, onToggleAll, onOpen, onContext }: FileTableProps) {
  const allSelected = entries.length > 0 && entries.every((entry) => selected.has(entry.name));
  const controllerMode = controllerModeEnabled();
  const [focusIndex, setFocusIndex] = useState(0);
  const listRef = useRef<HTMLDivElement | null>(null);
  const pressTimer = useRef<number | null>(null);
  const pressOrigin = useRef<{ x: number; y: number } | null>(null);
  const lastPointerType = useRef("");
  const suppressClickUntil = useRef(0);
  const lastTap = useRef<{ name: string; time: number } | null>(null);
  // Touch and controller input have no Ctrl/Shift modifiers. Once a
  // multi-selection exists, row clicks toggle within it instead of collapsing
  // the selection to the clicked row.
  const additiveSelectionMode = () =>
    controllerMode || lastPointerType.current === "touch" || lastPointerType.current === "pen";

  const cancelPress = useCallback(() => {
    if (pressTimer.current !== null) {
      window.clearTimeout(pressTimer.current);
      pressTimer.current = null;
    }
    pressOrigin.current = null;
  }, []);

  useEffect(() => () => cancelPress(), [cancelPress]);

  useEffect(() => {
    if (!controllerMode) return;
    setFocusIndex((index) => Math.min(index, Math.max(entries.length - 1, 0)));
  }, [controllerMode, entries.length]);

  const beginPress = (event: ReactPointerEvent<HTMLElement>, entry: DirEntry | null) => {
    lastPointerType.current = event.pointerType;
    // Mouse input keeps the native right-click menu and row dragging; only a
    // touch or pen needs a long-press substitute.
    if (event.pointerType === "mouse" || !onContext) return;
    cancelPress();
    const { clientX, clientY } = event;
    pressOrigin.current = { x: clientX, y: clientY };
    pressTimer.current = window.setTimeout(() => {
      pressTimer.current = null;
      pressOrigin.current = null;
      // The press is followed by a click at the same spot; ignore it so
      // releasing the finger cannot select the row or pick a menu item.
      suppressClickUntil.current = Date.now() + CLICK_SUPPRESS_MS;
      onContext(entry, { clientX, clientY, touch: true });
    }, LONG_PRESS_MS);
  };

  const movePress = (event: ReactPointerEvent<HTMLElement>) => {
    const origin = pressOrigin.current;
    if (!origin) return;
    if (Math.hypot(event.clientX - origin.x, event.clientY - origin.y) > LONG_PRESS_SLOP) cancelPress();
  };

  const contextPoint = (event: ReactMouseEvent): ContextPoint => {
    const touch =
      lastPointerType.current === "touch" ||
      lastPointerType.current === "pen" ||
      isTouchContextRequest(event);
    if (touch) suppressClickUntil.current = Date.now() + CLICK_SUPPRESS_MS;
    return { clientX: event.clientX, clientY: event.clientY, touch };
  };

  return (
    <div className="flex min-h-0 flex-1 flex-col overflow-hidden rounded-xl border border-abyss-600 bg-abyss-800">
      <div className="file-row-header grid items-center gap-2 border-b border-abyss-600 px-3 py-2 text-[11px] font-medium uppercase tracking-wider">
        <label className="flex items-center justify-start">
          <input
            type="checkbox"
            className="size-3.5 accent-accent-500 pointer-coarse:size-5"
            checked={allSelected}
            onChange={onToggleAll}
            aria-label="Select all"
          />
        </label>
        <SortButton label="Name" column="name" sort={sort} onSort={onSort} />
        <SortButton label="Size" column="size" sort={sort} onSort={onSort} className="justify-end" />
        <SortButton label="Modified" column="date" sort={sort} onSort={onSort} className="hidden sm:flex" />
      </div>

      <div
        ref={listRef}
        className="min-h-0 flex-1 overflow-y-auto"
        onContextMenu={(event) => {
          if (!onContext) return;
          event.preventDefault();
          cancelPress();
          onContext(null, contextPoint(event));
        }}
        onPointerDown={(event) => {
          // The row under the finger owns the gesture; only the empty area
          // around the rows opens the pane menu.
          if ((event.target as HTMLElement).closest('[role="row"]')) return;
          beginPress(event, null);
        }}
        onPointerMove={movePress}
        onPointerUp={cancelPress}
        onPointerCancel={cancelPress}
        onScroll={cancelPress}
      >
        {loading ? (
          <div className="flex h-full items-center justify-center gap-3 text-sm text-mist-500">
            <span className="size-4 animate-spin rounded-full border-2 border-mist-500/30 border-t-accent-400" />
            Loading…
          </div>
        ) : entries.length === 0 ? (
          <div className="flex h-full flex-col items-center justify-center gap-2 text-sm text-mist-500">
            <Icon name="folder" size={36} className="text-abyss-600" />
            <p>This folder is empty</p>
          </div>
        ) : (
          entries.map((entry, index) => {
            const isSelected = selected.has(entry.name);
            return (
              <div
                key={entry.name}
                role="row"
                tabIndex={controllerMode ? (index === focusIndex ? 0 : -1) : 0}
                onFocus={() => {
                  if (controllerMode) setFocusIndex(index);
                }}
                onClick={(event) => {
                  if (Date.now() < suppressClickUntil.current) return;
                  const target = event.target as HTMLElement;
                  if (target !== event.currentTarget && target.closest("button, input, a, select, textarea")) return;
                  // The PS4 browser keeps its face/shoulder buttons, so a
                  // controller-only cursor cannot rely on a separate Open
                  // button. A directory opens on a single click; its checkbox
                  // remains the way to select it for bulk actions.
                  if (controllerMode && entry.type === "dir") {
                    onOpen(entry);
                    return;
                  }
                  const touch = lastPointerType.current === "touch" || lastPointerType.current === "pen";
                  if (touch) {
                    const now = Date.now();
                    const previous = lastTap.current;
                    if (previous && previous.name === entry.name && now - previous.time <= DOUBLE_TAP_MS) {
                      lastTap.current = null;
                      onOpen(entry);
                      return;
                    }
                    lastTap.current = { name: entry.name, time: now };
                  } else {
                    lastTap.current = null;
                  }
                  onToggle(
                    entry.name,
                    event.ctrlKey ||
                      event.metaKey ||
                      event.shiftKey ||
                      (additiveSelectionMode() && selected.size > 1),
                  );
                }}
                onDoubleClick={() => {
                  // Touch double-tap is detected above; only the mouse uses dblclick.
                  if (lastPointerType.current === "mouse") onOpen(entry);
                }}
                onContextMenu={(event) => {
                  if (!onContext) return;
                  event.preventDefault();
                  event.stopPropagation();
                  cancelPress();
                  onContext(entry, contextPoint(event));
                }}
                onPointerDown={(event) => beginPress(event, entry)}
                onPointerMove={movePress}
                onPointerUp={cancelPress}
                onPointerCancel={cancelPress}
                onPointerLeave={cancelPress}
                draggable={Boolean(onRowDragStart)}
                onDragStart={(event) => onRowDragStart?.(entry, event)}
                onKeyDown={(event) => {
                  if (controllerMode && (event.key === "ArrowDown" || event.key === "ArrowUp")) {
                    event.preventDefault();
                    const step = event.key === "ArrowDown" ? 1 : -1;
                    const next = (index + step + entries.length) % entries.length;
                    listRef.current?.querySelectorAll<HTMLElement>('[role="row"]')[next]?.focus();
                    return;
                  }
                  if (controllerMode && (event.key === "ContextMenu" || (event.shiftKey && event.key === "F10"))) {
                    if (!onContext) return;
                    event.preventDefault();
                    const rect = event.currentTarget.getBoundingClientRect();
                    cancelPress();
                    onContext(entry, { clientX: rect.left + 16, clientY: rect.bottom, preserveSelection: true });
                    return;
                  }
                  const target = event.target as HTMLElement;
                  if (target !== event.currentTarget && target.closest("button, input, a, select, textarea")) return;
                  if (event.key === "Enter") onOpen(entry);
                  if (event.key === " ") {
                    event.preventDefault();
                    onToggle(entry.name, true);
                  }
                }}
                className={`relative grid cursor-default touch-manipulation items-center gap-2 border-b border-abyss-600 px-3 py-2 text-sm transition outline-none pointer-coarse:py-0 pointer-coarse:min-h-11 ${
                  isSelected
                    ? "bg-accent-500 text-white active:bg-accent-600"
                    : "text-mist-300 hover:bg-abyss-800 active:bg-abyss-700"
                }`}
              >
                <span
                  className="file-row-select flex items-center justify-start gap-1 self-stretch"
                  onClick={(event) => {
                    event.stopPropagation();
                    if (event.target === event.currentTarget) {
                      onToggle(entry.name, true);
                    }
                  }}
                >
                  <input
                    type="checkbox"
                    tabIndex={controllerMode ? -1 : undefined}
                    className="size-3.5 accent-accent-500 pointer-coarse:size-5"
                    checked={isSelected}
                    onChange={() => onToggle(entry.name, true)}
                    aria-label={`Select ${entry.name}`}
                  />
                  {onContext ? (
                    <button
                      type="button"
                      aria-label={`${t("Actions")} ${entry.name}`}
                      aria-haspopup="menu"
                      title={t("Actions")}
                      tabIndex={controllerMode ? -1 : undefined}
                      onClick={(event) => {
                        event.stopPropagation();
                        const rect = event.currentTarget.getBoundingClientRect();
                        cancelPress();
                        const touchPointer = lastPointerType.current === "touch" || lastPointerType.current === "pen";
                        onContext(entry, {
                          clientX: rect.right,
                          clientY: rect.bottom,
                          touch: controllerMode || touchPointer,
                          preserveSelection: true,
                        });
                      }}
                      onDoubleClick={(event) => event.stopPropagation()}
                      onPointerDown={(event) => {
                        lastPointerType.current = event.pointerType;
                        event.stopPropagation();
                      }}
                      className="file-row-action shrink-0 items-center justify-center rounded-lg text-mist-500 transition hover:bg-white/10 hover:text-mist-100 active:bg-white/15"
                    >
                      <Icon name="more" size={18} />
                    </button>
                  ) : null}
                </span>
                <span className="flex min-w-0 items-center gap-2.5">
                  <Icon
                    name={entryIcon(entry)}
                    size={17}
                    className={entry.type === "dir" ? "shrink-0 text-accent-400" : "shrink-0 text-mist-500"}
                  />
                  <span className={`truncate ${entry.type === "dir" ? "font-medium text-mist-100" : ""}`} title={entry.name}>
                    {entry.name}
                  </span>
                </span>
                <span className="text-right font-mono text-xs text-mist-500">{entry.type === "dir" ? "—" : formatSize(entry.size)}</span>
                <span className="hidden font-mono text-xs text-mist-500 sm:block">{formatDate(entry.date)}</span>
              </div>
            );
          })
        )}
      </div>
    </div>
  );
}
