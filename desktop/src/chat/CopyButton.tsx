import { useEffect, useRef, useState } from "react";

/** Puts `text` on the clipboard: the Clipboard API first, and where the webview refuses it (no permission, the window not
 *  focused), the old selection copy through a hidden textarea. True when either one took. */
export async function copyText(text: string): Promise<boolean> {
  try {
    if (navigator.clipboard?.writeText) {
      await navigator.clipboard.writeText(text);
      return true;
    }
  } catch {
    // refused: the selection copy below
  }
  const area = document.createElement("textarea");
  area.value = text;
  area.setAttribute("readonly", "");
  area.style.position = "fixed";
  area.style.opacity = "0";
  document.body.appendChild(area);
  area.select();
  try {
    return document.execCommand("copy");
  } catch {
    return false;
  } finally {
    area.remove();
  }
}

/** How long COPIED (or CAN'T COPY) stays before the button reads COPY again. */
const SAID_MS = 1500;

/** COPY, then COPIED for a moment (or CAN'T COPY, when neither way of copying took). `label` names what it copies, for the
 *  screen reader and the tests: "copy message", "copy code". */
export function CopyButton({ text, label }: { text: string; label: string }) {
  const [said, setSaid] = useState<"COPY" | "COPIED" | "CAN'T COPY">("COPY");
  const timer = useRef<number | undefined>(undefined);
  useEffect(() => () => window.clearTimeout(timer.current), []);
  const copy = async () => {
    const ok = await copyText(text);
    setSaid(ok ? "COPIED" : "CAN'T COPY");
    window.clearTimeout(timer.current);
    timer.current = window.setTimeout(() => setSaid("COPY"), SAID_MS);
  };
  return (
    <button type="button" className="link copy" aria-label={label} onClick={copy}>
      {said}
    </button>
  );
}
