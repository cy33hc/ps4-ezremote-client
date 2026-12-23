/**
 * The PS4's built-in browser identifies itself with a PlayStation 4 token in
 * its user agent, for example:
 *   Mozilla/5.0 (PlayStation 4 5.05) AppleWebKit/601.2 (KHTML, like Gecko)
 *
 * The controller-only interface is scoped to that browser. Use
 * `?controller=1` to force it on another browser while developing and
 * `?controller=0` to turn it off on the console.
 */
const PS4_BROWSER = /PlayStation 4\b/i;

function query(name: string): string | null {
  if (typeof window === "undefined") return null;
  try {
    return new URLSearchParams(window.location.search).get(name);
  } catch {
    return null;
  }
}

export function isPs4Browser(): boolean {
  return typeof navigator !== "undefined" && PS4_BROWSER.test(navigator.userAgent);
}

export function controllerModeEnabled(): boolean {
  const override = query("controller");
  if (override === "1") return true;
  if (override === "0") return false;
  return isPs4Browser();
}

export function inputDebugEnabled(): boolean {
  return query("inputdebug") === "1";
}

/**
 * Adds the root-level marker used by the controller-only CSS rules. Call once
 * before the first render so rows and the action buttons get the right size.
 */
export function initializeControllerMode(): void {
  if (typeof document === "undefined") return;
  document.documentElement.dataset.controller = controllerModeEnabled() ? "true" : "false";
}
