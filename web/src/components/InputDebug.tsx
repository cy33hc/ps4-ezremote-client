import { useEffect, useRef, useState } from "react";

import { controllerModeEnabled, inputDebugEnabled, isPs4Browser } from "../lib/controller";

interface DebugLine {
  id: number;
  text: string;
}

/**
 * Temporary Phase-0 instrumentation for the PS4 browser. Open the web UI with
 * `?inputdebug=1` to see whether the controller produces keyboard, pointer, or
 * Gamepad API events. This panel does not receive pointer events itself.
 */
export function InputDebug() {
  const [lines, setLines] = useState<DebugLine[]>([]);
  const [gamepad, setGamepad] = useState("none");
  const nextId = useRef(0);
  const lastButtons = useRef("");

  useEffect(() => {
    if (!inputDebugEnabled()) return;

    const push = (text: string) => {
      const id = nextId.current++;
      setLines((current) => [...current.slice(-11), { id, text }]);
    };

    const onKeyDown = (event: KeyboardEvent) => {
      push(`key key=${event.key} code=${event.code} shift=${event.shiftKey} repeat=${event.repeat}`);
    };
    const onPointerDown = (event: PointerEvent) => {
      push(`pointerdown type=${event.pointerType} button=${event.button} x=${Math.round(event.clientX)} y=${Math.round(event.clientY)}`);
    };
    let lastMove = 0;
    const onPointerMove = (event: PointerEvent) => {
      const now = performance.now();
      if (now - lastMove < 500) return;
      lastMove = now;
      push(`pointermove type=${event.pointerType} x=${Math.round(event.clientX)} y=${Math.round(event.clientY)}`);
    };
    const onClick = (event: MouseEvent) => {
      const target = event.target instanceof Element ? event.target.tagName : "?";
      push(`click target=${target}`);
    };
    let lastWheel = 0;
    const onWheel = (event: WheelEvent) => {
      const now = performance.now();
      if (now - lastWheel < 300) return;
      lastWheel = now;
      push(`wheel dx=${Math.round(event.deltaX)} dy=${Math.round(event.deltaY)}`);
    };
    window.addEventListener("keydown", onKeyDown);
    window.addEventListener("pointerdown", onPointerDown, true);
    window.addEventListener("pointermove", onPointerMove, true);
    window.addEventListener("click", onClick, true);
    window.addEventListener("wheel", onWheel, { passive: true, capture: true });

    const poll = () => {
      if (typeof navigator.getGamepads !== "function") {
        setGamepad("gamepad API unavailable");
        return;
      }
      const pad = Array.from(navigator.getGamepads()).find(Boolean);
      if (!pad) {
        setGamepad("none");
        lastButtons.current = "";
        return;
      }

      const pressed = pad.buttons.flatMap((button, index) => (button.pressed ? [index] : []));
      const axes = pad.axes.map((value) => value.toFixed(2)).join(",");
      setGamepad(`${pad.id} buttons=[${pressed.join(",")}] axes=[${axes}]`);

      const signature = pressed.join(",");
      if (signature !== lastButtons.current) {
        lastButtons.current = signature;
        push(`gamepad buttons=[${signature}] axes=[${axes}]`);
      }
    };

    poll();
    const timer = window.setInterval(poll, 100);

    return () => {
      window.removeEventListener("keydown", onKeyDown);
      window.removeEventListener("pointerdown", onPointerDown, true);
      window.removeEventListener("pointermove", onPointerMove, true);
      window.removeEventListener("click", onClick, true);
      window.removeEventListener("wheel", onWheel, true);
      window.clearInterval(timer);
    };
  }, []);

  if (!inputDebugEnabled()) return null;

  const info = [
    `UA ${navigator.userAgent}`,
    `platform=${navigator.platform} touch=${navigator.maxTouchPoints} ps4=${isPs4Browser()} controller=${controllerModeEnabled()}`,
    ["hover:none", "hover:hover", "pointer:coarse", "pointer:fine", "any-pointer:coarse"]
      .map((query) => `${query}=${window.matchMedia(`(${query})`).matches}`)
      .join(" "),
  ];

  return (
    <div className="pointer-events-none fixed bottom-2 left-2 z-[100] max-h-[60vh] w-[92vw] max-w-[34rem] overflow-hidden rounded-lg border border-accent-500/40 bg-black/85 p-2 font-mono text-[10px] leading-tight text-lime-300 shadow-2xl">
      <div className="font-semibold text-lime-200">Input debug</div>
      {info.map((line) => (
        <div key={line} className="break-all text-lime-200/90">
          {line}
        </div>
      ))}
      <div className="break-all text-lime-400/80">gamepad: {gamepad}</div>
      <div className="mt-1 space-y-0.5 break-all">
        {lines.map((line) => (
          <div key={line.id}>{line.text}</div>
        ))}
      </div>
    </div>
  );
}
