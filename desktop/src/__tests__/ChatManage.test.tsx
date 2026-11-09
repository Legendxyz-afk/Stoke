import { act, fireEvent, render, screen, waitFor, within } from "@testing-library/react";
import { afterEach, beforeEach, describe, expect, it, vi, type MockInstance } from "vitest";

vi.mock("../ipc/api", async () => ({ api: (await import("./testApi")).mockApi() }));

import { ChatTab } from "../chat/ChatTab";
import { api } from "../ipc/api";
import type { Chat } from "../ipc/bindings/Chat";
import type { ChatView } from "../ipc/bindings/ChatView";
import { captureHostErrors, chat, models, msg, overview, view, withTurn } from "./testApi";

// Renaming, deleting and finding chats, from the chat list. RENAME and DELETE belong to the open chat; DELETE asks first,
// and is not offered while a reply is being written there (the host refuses it then too). The search box asks the host,
// which looks in every chat's name and messages.

const plan: Chat = { ...chat, id: "c2", title: "Plan the Q3 budget", active_leaf_id: null, updated_ms: 1 };
const planView: ChatView = { chat: plan, messages: [] };

const list = () => screen.getByRole("navigation");
const names = () => [...list().querySelectorAll(".chat-item .ell:first-child")].map((el) => el.textContent);

let hostErrors: MockInstance<typeof console.error>;
beforeEach(() => {
  vi.clearAllMocks();
  vi.mocked(api.models).mockResolvedValue(models);
  vi.mocked(api.chats).mockResolvedValue([chat, plan]);
  vi.mocked(api.chat).mockImplementation(async (id: string) => (id === "c2" ? planView : view));
  hostErrors = captureHostErrors();
});
afterEach(() => {
  hostErrors.mockRestore();
});

async function opened() {
  render(<ChatTab overview={overview} />);
  await screen.findByText("Verdict: HOLD.");
  await waitFor(() => expect(names()).toEqual(["Long or wait?", "Plan the Q3 budget"]));
}

describe("renaming a chat", () => {
  it("edits the open chat's name in place, and Enter keeps it", async () => {
    vi.mocked(api.renameChat).mockResolvedValue({ ...chat, title: "Bitcoin entry" });
    await opened();
    fireEvent.click(within(list()).getByRole("button", { name: "RENAME" }));
    const box = within(list()).getByRole("textbox", { name: "chat name" });
    expect((box as HTMLInputElement).value).toBe("Long or wait?");
    vi.mocked(api.chats).mockResolvedValue([{ ...chat, title: "Bitcoin entry" }, plan]);
    fireEvent.change(box, { target: { value: "Bitcoin entry" } });
    fireEvent.keyDown(box, { key: "Enter" });
    await waitFor(() => expect(names()).toEqual(["Bitcoin entry", "Plan the Q3 budget"]));
    expect(api.renameChat).toHaveBeenCalledTimes(1);
    expect(api.renameChat).toHaveBeenCalledWith("c1", "Bitcoin entry");
    expect(within(list()).queryByRole("textbox", { name: "chat name" })).toBeNull();
  });

  it("leaves the name alone on Escape, on an empty name and on the same name", async () => {
    await opened();
    for (const [value, key] of [["Something else", "Escape"], ["   ", "Enter"], ["Long or wait?", "Enter"]]) {
      fireEvent.click(within(list()).getByRole("button", { name: "RENAME" }));
      const box = within(list()).getByRole("textbox", { name: "chat name" });
      fireEvent.change(box, { target: { value } });
      fireEvent.keyDown(box, { key });
      expect(within(list()).queryByRole("textbox", { name: "chat name" })).toBeNull();
    }
    expect(api.renameChat).not.toHaveBeenCalled();
    expect(names()).toEqual(["Long or wait?", "Plan the Q3 budget"]);
  });

  it("keeps a name typed and then left (the box loses the focus)", async () => {
    vi.mocked(api.renameChat).mockResolvedValue({ ...chat, title: "Kept on blur" });
    await opened();
    fireEvent.click(within(list()).getByRole("button", { name: "RENAME" }));
    const box = within(list()).getByRole("textbox", { name: "chat name" });
    fireEvent.change(box, { target: { value: "Kept on blur" } });
    fireEvent.blur(box);
    await waitFor(() => expect(api.renameChat).toHaveBeenCalledWith("c1", "Kept on blur"));
    expect(api.renameChat).toHaveBeenCalledTimes(1);
  });

  it("shows the host's words when it refuses", async () => {
    vi.mocked(api.renameChat).mockRejectedValue("no such chat");
    await opened();
    fireEvent.click(within(list()).getByRole("button", { name: "RENAME" }));
    const box = within(list()).getByRole("textbox", { name: "chat name" });
    fireEvent.change(box, { target: { value: "Anything" } });
    fireEvent.keyDown(box, { key: "Enter" });
    expect(await screen.findByText(/no such chat/)).toBeTruthy();
  });
});

describe("deleting a chat", () => {
  it("asks first, and NO keeps the chat", async () => {
    await opened();
    fireEvent.click(within(list()).getByRole("button", { name: "DELETE" }));
    expect(within(list()).getByText("DELETE THIS CHAT?")).toBeTruthy();
    fireEvent.click(within(list()).getByRole("button", { name: "NO" }));
    expect(within(list()).queryByText("DELETE THIS CHAT?")).toBeNull();
    expect(api.deleteChat).not.toHaveBeenCalled();
  });

  it("deletes the open chat on YES and opens the next one in the list", async () => {
    await opened();
    fireEvent.click(within(list()).getByRole("button", { name: "DELETE" }));
    vi.mocked(api.chats).mockResolvedValue([plan]);
    await act(async () => {
      fireEvent.click(within(list()).getByRole("button", { name: "YES, DELETE" }));
    });
    expect(api.deleteChat).toHaveBeenCalledWith("c1");
    await waitFor(() => expect(names()).toEqual(["Plan the Q3 budget"]));
    await waitFor(() => expect(api.chat).toHaveBeenLastCalledWith("c2"));
    expect(screen.queryByText("Verdict: HOLD.")).toBeNull();
  });

  it("leaves no chat open when the last one goes", async () => {
    vi.mocked(api.chats).mockResolvedValue([chat]);
    render(<ChatTab overview={overview} />);
    await screen.findByText("Verdict: HOLD.");
    fireEvent.click(within(list()).getByRole("button", { name: "DELETE" }));
    vi.mocked(api.chats).mockResolvedValue([]);
    await act(async () => {
      fireEvent.click(within(list()).getByRole("button", { name: "YES, DELETE" }));
    });
    expect(await screen.findByText("Type a message to start a chat.")).toBeTruthy();
    expect(within(list()).getByText("No chats yet.")).toBeTruthy();
  });

  it("is not offered while a reply is being written in the chat", async () => {
    const streaming = withTurn(view, "and now?", msg({ id: "a3", role: "assistant", parent_id: "u3", content: "Buy", status: "streaming" }));
    vi.mocked(api.chat).mockImplementation(async (id: string) => (id === "c2" ? planView : streaming));
    render(<ChatTab overview={overview} />);
    await screen.findByText("Buy");
    const del = within(list()).getByRole("button", { name: "DELETE" });
    expect((del as HTMLButtonElement).disabled).toBe(true);
    expect(del.getAttribute("title")).toBe("stop the reply first");
  });

  it("shows the host's words when it refuses, and the chat stays", async () => {
    vi.mocked(api.deleteChat).mockRejectedValue("a reply is being written in this chat: stop it, then delete the chat");
    await opened();
    fireEvent.click(within(list()).getByRole("button", { name: "DELETE" }));
    await act(async () => {
      fireEvent.click(within(list()).getByRole("button", { name: "YES, DELETE" }));
    });
    expect(await screen.findByText(/stop it, then delete the chat/)).toBeTruthy();
    expect(names()).toEqual(["Long or wait?", "Plan the Q3 budget"]);
  });
});

describe("finding a chat", () => {
  it("asks the host and shows only the chats it found, in the list's order", async () => {
    vi.mocked(api.searchChats).mockResolvedValue(["c2"]);
    await opened();
    fireEvent.change(within(list()).getByRole("searchbox", { name: "search chats" }), { target: { value: "budget" } });
    await waitFor(() => expect(names()).toEqual(["Plan the Q3 budget"]));
    expect(api.searchChats).toHaveBeenLastCalledWith("budget");
    // The open chat stays open in the middle while the list shows the search.
    expect(screen.getByText("Verdict: HOLD.")).toBeTruthy();
  });

  it("says so when no chat has it, and Escape brings every chat back", async () => {
    vi.mocked(api.searchChats).mockResolvedValue([]);
    await opened();
    const box = within(list()).getByRole("searchbox", { name: "search chats" });
    fireEvent.change(box, { target: { value: "zebra" } });
    expect(await within(list()).findByText("No chat has “zebra”.")).toBeTruthy();
    fireEvent.keyDown(box, { key: "Escape" });
    await waitFor(() => expect(names()).toEqual(["Long or wait?", "Plan the Q3 budget"]));
    expect((box as HTMLInputElement).value).toBe("");
  });

  it("asks nothing for an empty or blank search", async () => {
    await opened();
    fireEvent.change(within(list()).getByRole("searchbox", { name: "search chats" }), { target: { value: "   " } });
    await new Promise((r) => setTimeout(r, 300));
    expect(api.searchChats).not.toHaveBeenCalled();
    expect(names()).toEqual(["Long or wait?", "Plan the Q3 budget"]);
  });

  it("has no search box while there is no chat", async () => {
    vi.mocked(api.chats).mockResolvedValue([]);
    render(<ChatTab overview={overview} />);
    expect(await screen.findByText("No chats yet.")).toBeTruthy();
    expect(screen.queryByRole("searchbox", { name: "search chats" })).toBeNull();
  });
});
