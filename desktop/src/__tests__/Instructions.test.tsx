import { act, fireEvent, render, screen, waitFor, within } from "@testing-library/react";
import { afterEach, beforeEach, describe, expect, it, vi, type MockInstance } from "vitest";

vi.mock("../ipc/api", async () => ({ api: (await import("./testApi")).mockApi() }));

import { ChatTab } from "../chat/ChatTab";
import { api } from "../ipc/api";
import type { ChatView } from "../ipc/bindings/ChatView";
import { captureHostErrors, chat, models, overview, view } from "./testApi";

// INSTRUCTIONS, in the panel on the right: the open chat's own instructions, sent as the system message of every turn in place
// of the model's prompt. The chat of the fixture is on nexus, whose prompt comes from its Modelfile.

const withInstructions = (text: string | null): ChatView => ({ ...view, chat: { ...chat, system_prompt: text } });
const panel = () => screen.getByRole("complementary");

let hostErrors: MockInstance<typeof console.error>;
beforeEach(() => {
  vi.clearAllMocks();
  vi.mocked(api.models).mockResolvedValue(models);
  vi.mocked(api.chats).mockResolvedValue([chat]);
  vi.mocked(api.chat).mockResolvedValue(view);
  hostErrors = captureHostErrors();
});
afterEach(() => {
  hostErrors.mockRestore();
});

async function opened() {
  render(<ChatTab overview={overview} />);
  await screen.findByText("Verdict: HOLD.");
}

describe("a chat's instructions", () => {
  it("says the chat uses the model's own prompt while it has none of its own", async () => {
    await opened();
    expect(within(panel()).getByText("INSTRUCTIONS")).toBeTruthy();
    expect(within(panel()).getByText("None: this chat uses the model's own prompt (from Modelfile).")).toBeTruthy();
    expect(within(panel()).queryByRole("button", { name: "CLEAR" })).toBeNull();
  });

  it("says the model answers as it was made to, on a model with no prompt", async () => {
    vi.mocked(api.chat).mockResolvedValue({ ...view, chat: { ...chat, model_id: "file:q" } });
    await opened();
    expect(within(panel()).getByText("None: the model answers as it was made to.")).toBeTruthy();
  });

  it("opens a box on EDIT, and SAVE keeps what is in it", async () => {
    vi.mocked(api.setChatInstructions).mockResolvedValue({ ...chat, system_prompt: "Answer in short bullet points." });
    await opened();
    fireEvent.click(within(panel()).getByRole("button", { name: "EDIT" }));
    const box = within(panel()).getByRole("textbox", { name: "instructions" });
    expect((box as HTMLTextAreaElement).value).toBe("");
    expect(within(panel()).getByText("Sent with every message in this chat, in place of the model's own prompt (from Modelfile).")).toBeTruthy();
    fireEvent.change(box, { target: { value: "Answer in short bullet points." } });
    vi.mocked(api.chat).mockResolvedValue(withInstructions("Answer in short bullet points."));
    await act(async () => {
      fireEvent.click(within(panel()).getByRole("button", { name: "SAVE" }));
    });
    expect(api.setChatInstructions).toHaveBeenCalledWith("c1", "Answer in short bullet points.");
    expect(await within(panel()).findByText("Answer in short bullet points.")).toBeTruthy();
    expect(within(panel()).queryByRole("textbox", { name: "instructions" })).toBeNull();
  });

  it("starts the box from the chat's instructions, keeps their lines, and leaves them on CANCEL and on Escape", async () => {
    vi.mocked(api.chat).mockResolvedValue(withInstructions("Be brief.\n- bullets"));
    await opened();
    const shown = within(panel()).getByText(/Be brief\./);
    expect(shown.textContent).toBe("Be brief.\n- bullets");
    fireEvent.click(within(panel()).getByRole("button", { name: "EDIT" }));
    const box = within(panel()).getByRole("textbox", { name: "instructions" });
    expect((box as HTMLTextAreaElement).value).toBe("Be brief.\n- bullets");
    fireEvent.change(box, { target: { value: "something else" } });
    fireEvent.click(within(panel()).getByRole("button", { name: "CANCEL" }));
    fireEvent.click(within(panel()).getByRole("button", { name: "EDIT" }));
    fireEvent.keyDown(within(panel()).getByRole("textbox", { name: "instructions" }), { key: "Escape" });
    expect(within(panel()).queryByRole("textbox", { name: "instructions" })).toBeNull();
    expect(api.setChatInstructions).not.toHaveBeenCalled();
  });

  it("takes them away on CLEAR", async () => {
    vi.mocked(api.chat).mockResolvedValue(withInstructions("Be brief."));
    vi.mocked(api.setChatInstructions).mockResolvedValue({ ...chat, system_prompt: null });
    await opened();
    vi.mocked(api.chat).mockResolvedValue(view);
    await act(async () => {
      fireEvent.click(within(panel()).getByRole("button", { name: "CLEAR" }));
    });
    expect(api.setChatInstructions).toHaveBeenCalledWith("c1", "");
    expect(await within(panel()).findByText("None: this chat uses the model's own prompt (from Modelfile).")).toBeTruthy();
  });

  it("shows the host's words when it refuses", async () => {
    vi.mocked(api.setChatInstructions).mockRejectedValue("a chat's instructions can be at most 2,000 characters");
    await opened();
    fireEvent.click(within(panel()).getByRole("button", { name: "EDIT" }));
    fireEvent.change(within(panel()).getByRole("textbox", { name: "instructions" }), { target: { value: "x" } });
    await act(async () => {
      fireEvent.click(within(panel()).getByRole("button", { name: "SAVE" }));
    });
    expect(await screen.findByText(/at most 2,000 characters/)).toBeTruthy();
  });

  it("is not there while no chat is open", async () => {
    vi.mocked(api.chats).mockResolvedValue([]);
    render(<ChatTab overview={overview} />);
    await waitFor(() => expect(screen.getByText("Type a message to start a chat.")).toBeTruthy());
    expect(within(panel()).queryByText("INSTRUCTIONS")).toBeNull();
  });
});
