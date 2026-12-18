import { Modal } from "./Modal";
import { formatSize } from "../lib/format";
import type { DownloadTask, PersistedDownload } from "../lib/downloads";
import { t } from "../i18n";

interface DownloadsDialogProps {
  tasks: DownloadTask[];
  resumable: PersistedDownload[];
  onClose: () => void;
  onCancel: (id: string) => void;
  onResume: (id: string) => void;
  onRemoveTask: (id: string) => void;
  onRemovePersisted: (id: string) => void;
  onClearFinished: () => void;
}

const STATE_LABEL: Record<DownloadTask["state"], string> = {
  running: "Downloading",
  done: "Done",
  failed: "Failed",
  cancelled: "Cancelled",
};

const STATE_CLASS: Record<DownloadTask["state"], string> = {
  running: "text-amber-400",
  done: "text-mint-400",
  failed: "text-rose-400",
  cancelled: "text-mist-500",
};

function progressOf(loaded: number, size: number): number {
  return size > 0 ? Math.min(100, Math.round((loaded / size) * 100)) : 0;
}

export function DownloadsDialog({
  tasks,
  resumable,
  onClose,
  onCancel,
  onResume,
  onRemoveTask,
  onRemovePersisted,
  onClearFinished,
}: DownloadsDialogProps) {
  const rows = [...tasks].reverse();
  const finished = tasks.some((task) => task.state !== "running");

  return (
    <Modal
      title="Downloads"
      subtitle={rows.length + resumable.length > 0 ? `${rows.length + resumable.length} item${rows.length + resumable.length > 1 ? "s" : ""}` : undefined}
      width="max-w-3xl"
      panelClassName="min-h-[20rem] sm:min-h-0 [@media(max-height:520px)]:min-h-[30rem]"
      onClose={onClose}
      footer={
        <>
          {finished ? (
            <button
              type="button"
              onClick={onClearFinished}
              className="mr-auto rounded-lg border border-white/10 px-3 py-1.5 text-sm font-medium text-mist-200 transition hover:bg-white/5"
            >
              {t("Clear completed")}
            </button>
          ) : (
            <span className="mr-auto" />
          )}
          <button type="button" onClick={onClose} className="rounded-lg bg-accent-500 px-3 py-1.5 text-sm font-semibold text-white transition hover:bg-accent-600">
            {t("Close")}
          </button>
        </>
      }
    >
      {rows.length === 0 && resumable.length === 0 ? (
        <p className="py-6 text-center text-sm text-mist-500">{t("No downloads yet.")}</p>
      ) : (
        <ul className="max-h-[60vh] space-y-3 overflow-y-auto [@media(max-height:520px)]:max-h-none">
          {resumable.map((item) => (
            <li key={`persisted-${item.id}`} className="rounded-lg border border-abyss-600 bg-abyss-800 p-3">
              <div className="flex items-center gap-3">
                <span className="min-w-0 flex-1 truncate font-mono text-sm text-mist-100" title={item.filename}>
                  {item.filename}
                </span>
                <span className="shrink-0 text-xs text-mist-500">{t("Interrupted earlier")}</span>
                <button
                  type="button"
                  onClick={() => onResume(item.id)}
                  className="shrink-0 rounded-md border border-accent-400/40 px-2 py-0.5 text-[11px] font-medium text-accent-300 transition hover:bg-accent-400/10"
                >
                  {t("Resume")}
                </button>
                <button
                  type="button"
                  onClick={() => onRemovePersisted(item.id)}
                  className="shrink-0 rounded-md border border-white/10 px-2 py-0.5 text-[11px] font-medium text-mist-300 transition hover:bg-white/5"
                >
                  {t("Remove")}
                </button>
              </div>
              <div className="mt-2 flex items-center gap-3">
                <span className="h-2.5 min-w-0 flex-1 overflow-hidden rounded-full bg-abyss-700">
                  <span className="block h-full rounded-full bg-mist-500" style={{ width: `${progressOf(item.loaded, item.size)}%` }} />
                </span>
                <span className="shrink-0 font-mono text-xs text-mist-300">
                  {progressOf(item.loaded, item.size)}% · {formatSize(String(item.loaded))}
                  {item.size > 0 ? ` / ${formatSize(String(item.size))}` : ""}
                </span>
              </div>
            </li>
          ))}
          {rows.map((task) => {
            const pct = progressOf(task.loaded, task.size);
            return (
              <li key={task.id} className="rounded-lg border border-abyss-600 bg-abyss-800 p-3">
                <div className="flex items-center gap-3">
                  <span className="min-w-0 flex-1 truncate font-mono text-sm text-mist-100" title={task.filename}>
                    {task.filename}
                  </span>
                  <span className={`shrink-0 text-xs ${STATE_CLASS[task.state]}`}>
                    {t(STATE_LABEL[task.state])}
                    {task.speed > 0 && task.state === "running" ? (
                      <span className="ml-2 font-mono text-mist-300">{(task.speed / 1048576).toFixed(3)} MB/s</span>
                    ) : null}
                  </span>
                  {task.state === "running" ? (
                    <button
                      type="button"
                      onClick={() => onCancel(task.id)}
                      className="shrink-0 rounded-md border border-rose-400/40 px-2 py-0.5 text-[11px] font-medium text-rose-300 transition hover:bg-rose-400/10"
                    >
                      {t("Cancel")}
                    </button>
                  ) : task.state === "done" ? (
                    <button
                      type="button"
                      onClick={() => onRemoveTask(task.id)}
                      className="shrink-0 rounded-md border border-white/10 px-2 py-0.5 text-[11px] font-medium text-mist-300 transition hover:bg-white/5"
                    >
                      {t("Remove")}
                    </button>
                  ) : (
                    <>
                      <button
                        type="button"
                        onClick={() => onResume(task.id)}
                        className="shrink-0 rounded-md border border-accent-400/40 px-2 py-0.5 text-[11px] font-medium text-accent-300 transition hover:bg-accent-400/10"
                      >
                        {t("Resume")}
                      </button>
                      <button
                        type="button"
                        onClick={() => onRemoveTask(task.id)}
                        className="shrink-0 rounded-md border border-white/10 px-2 py-0.5 text-[11px] font-medium text-mist-300 transition hover:bg-white/5"
                      >
                        {t("Remove")}
                      </button>
                    </>
                  )}
                </div>
                {task.message ? (
                  <p className="mt-1 truncate text-[11px] text-amber-400" title={task.message}>
                    {task.message}
                  </p>
                ) : null}
                {task.error ? (
                  <p className="mt-1 truncate text-[11px] text-rose-400" title={task.error}>
                    {task.error}
                  </p>
                ) : null}
                <div className="mt-2 flex items-center gap-3">
                  <span className="h-2.5 min-w-0 flex-1 overflow-hidden rounded-full bg-abyss-700">
                    <span
                      className={`block h-full rounded-full ${
                        task.state === "failed" ? "bg-rose-400" : task.state === "done" ? "bg-mint-400" : "bg-accent-500"
                      }`}
                      style={{ width: `${pct}%` }}
                    />
                  </span>
                  <span className="shrink-0 font-mono text-xs text-mist-300">
                    {pct}% · {formatSize(String(task.loaded))}
                    {task.size > 0 ? ` / ${formatSize(String(task.size))}` : ""}
                  </span>
                </div>
              </li>
            );
          })}
        </ul>
      )}
    </Modal>
  );
}