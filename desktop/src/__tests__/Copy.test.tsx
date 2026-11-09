import { act, fireEvent, render, screen } from "@testing-library/react";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { Markdown, StreamingMarkdown } from "../chat/Markdown";
import { MessageRow } from "../chat/MessageView";
import type { Message } from "../ipc/bindings/Message";
import { msg } from "./testApi";

// COPY: a settled message puts its own text on the clipboard (the Markdown as the model wrote it), and each code block of a
// settled reply puts exactly its code there. Nothing is offered while a reply is still being written: a copy taken then
// would be cut short without saying so.

let writeText: ReturnType<typeof vi.fn>;
let execCommand: ReturnType<typeof vi.fn>;

beforeEach(() => {
  writeText = vi.fn().mockResolvedValue(undefined);
  Object.defineProperty(navigator, "clipboard", { value: { writeText }, configurable: true });
  execCommand = vi.fn(() => true);
  Object.defineProperty(document, "execCommand", { value: execCommand, configurable: true });
});

afterEach(() => {
  vi.useRealTimers();
});

const row = (m: Partial<Message>, liveText: string | null = null, pending = false) => (
  <MessageRow
    mv={{ message: msg({ id: "a1", role: "assistant", content: "", status: "done", ...m }), version: 1, versions: 1, sibling_ids: ["a1"] }}
    liveText={liveText}
    pending={pending ? { since: 0, loading: null } : null}
    onVersion={() => {}}
  />
);

const press = async (button: HTMLElement) => {
  await act(async () => {
    fireEvent.click(button);
  });
};

describe("copying a message", () => {
  it("puts a settled reply's whole text on the clipboard, as written, and says so", async () => {
    const reply = "**HOLD** at ₹68,400.\n\n```py\nprint(1)\n```";
    render(row({ content: reply }));
    const button = screen.getByRole("button", { name: "copy message" });
    expect(button.textContent).toBe("COPY");
    await press(button);
    expect(writeText).toHaveBeenCalledWith(reply);
    expect(button.textContent).toBe("COPIED");
  });

  it("goes back to COPY after a moment", async () => {
    vi.useFakeTimers();
    render(row({ content: "hello" }));
    const button = screen.getByRole("button", { name: "copy message" });
    await press(button);
    expect(button.textContent).toBe("COPIED");
    act(() => {
      vi.advanceTimersByTime(1600);
    });
    expect(button.textContent).toBe("COPY");
  });

  it("copies the user's own message too", async () => {
    render(row({ role: "user", content: "what is 2+2?" }));
    await press(screen.getByRole("button", { name: "copy message" }));
    expect(writeText).toHaveBeenCalledWith("what is 2+2?");
  });

  it("offers nothing while the reply is being written, or before its first token", () => {
    render(row({ content: "", status: "streaming" }, "half a rep"));
    expect(screen.queryByRole("button", { name: "copy message" })).toBeNull();
    render(row({ content: "", status: "streaming" }, null, true));
    expect(screen.queryByRole("button", { name: "copy message" })).toBeNull();
  });

  it("offers nothing for an empty message (a reply stopped before its first token)", () => {
    render(row({ content: "", status: "stopped" }));
    expect(screen.queryByRole("button", { name: "copy message" })).toBeNull();
  });

  it("falls back to a selection copy when the Clipboard API refuses", async () => {
    writeText.mockRejectedValue(new Error("not allowed"));
    render(row({ content: "fallback text" }));
    const button = screen.getByRole("button", { name: "copy message" });
    await press(button);
    expect(execCommand).toHaveBeenCalledWith("copy");
    expect(button.textContent).toBe("COPIED");
    expect(document.querySelector("textarea")).toBeNull(); // the helper's textarea is gone again
  });

  it("says it could not copy when neither way works", async () => {
    writeText.mockRejectedValue(new Error("not allowed"));
    execCommand.mockReturnValue(false);
    render(row({ content: "nowhere to go" }));
    const button = screen.getByRole("button", { name: "copy message" });
    await press(button);
    expect(button.textContent).toBe("CAN'T COPY");
  });
});

describe("copying a code block", () => {
  const reply = "Two ways:\n\n```rust\nfn main() {\n    println!(\"hi\");\n}\n```\n\nand\n\n```\nplain\n  indented\n```";

  it("gives each code block of a settled reply its own button, which copies exactly that code", async () => {
    render(<Markdown text={reply} copyable />);
    const buttons = screen.getAllByRole("button", { name: "copy code" });
    expect(buttons).toHaveLength(2);
    await press(buttons[0]);
    expect(writeText).toHaveBeenLastCalledWith('fn main() {\n    println!("hi");\n}');
    await press(buttons[1]);
    expect(writeText).toHaveBeenLastCalledWith("plain\n  indented");
  });

  it("leaves inline code alone", () => {
    render(<Markdown text="use `cargo test` here" copyable />);
    expect(screen.queryByRole("button", { name: "copy code" })).toBeNull();
  });

  it("offers nothing on a reply that is still being written", () => {
    render(<StreamingMarkdown text={reply} />);
    expect(screen.queryByRole("button", { name: "copy code" })).toBeNull();
  });

  it("puts the button on a settled reply in the chat", () => {
    render(row({ content: reply }));
    expect(screen.getAllByRole("button", { name: "copy code" })).toHaveLength(2);
  });
});
