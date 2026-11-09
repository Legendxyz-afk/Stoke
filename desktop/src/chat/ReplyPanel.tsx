import { useEffect, useState } from "react";
import { commas, secs } from "../format";
import type { Chat } from "../ipc/bindings/Chat";
import type { ModelInfo } from "../ipc/bindings/ModelInfo";
import type { Overview } from "../ipc/bindings/Overview";
import type { Live, SavedStats } from "./stream";

/** The most a chat's instructions can hold, in characters (the host's `store::INSTRUCTIONS_MAX`). */
const INSTRUCTIONS_MAX = 2000;

/** INSTRUCTIONS: the open chat's own instructions, sent as the system message of every turn in place of the model's prompt.
 *  EDIT opens a box (SAVE keeps what is in it, and empty takes them away; CANCEL or Escape leaves them); CLEAR takes them
 *  away, and the chat has the model's own prompt again, if the model has one. */
function Instructions({ chat, model, onSave }: { chat: Chat; model: ModelInfo | undefined; onSave: (text: string) => void }) {
  const [editing, setEditing] = useState<string | null>(null);
  useEffect(() => {
    setEditing(null); // another chat: no box left open on it
  }, [chat.id]);
  const own = chat.system_prompt;
  const modelPrompt = model?.system_prompt
    ? `the model's own prompt${model.system_source ? ` (from ${model.system_source})` : ""}`
    : null;
  const save = (text: string) => {
    setEditing(null);
    if (text.trim() !== (own ?? "")) onSave(text);
  };
  return (
    <div className="section">
      <div className="section-head">
        <span className="cap">INSTRUCTIONS</span>
        {editing === null && (
          <span className="section-actions">
            {own && <button className="link" onClick={() => onSave("")}>CLEAR</button>}
            <button className="link" onClick={() => setEditing(own ?? "")}>EDIT</button>
          </span>
        )}
      </div>
      {editing === null ? (
        own ? (
          <div className="instructions">{own}</div>
        ) : (
          <span className="mono dim instructions-note">
            {modelPrompt ? `None: this chat uses ${modelPrompt}.` : "None: the model answers as it was made to."}
          </span>
        )
      ) : (
        <>
          <textarea
            aria-label="instructions"
            className="instructions-box"
            value={editing}
            maxLength={INSTRUCTIONS_MAX}
            autoFocus
            placeholder="How should the model answer in this chat? For example: answer in short bullet points."
            onChange={(e) => setEditing(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Escape") {
                e.preventDefault();
                setEditing(null);
              }
            }}
          />
          <span className="mono dim instructions-note">
            Sent with every message in this chat{modelPrompt ? `, in place of ${modelPrompt}` : ""}.
          </span>
          <span className="section-actions">
            <button className="link" onClick={() => save(editing)}>SAVE</button>
            <button className="link" onClick={() => setEditing(null)}>CANCEL</button>
          </span>
        </>
      )}
    </div>
  );
}

export function ReplyPanel({ chat, modelId, models, overview, live, busy, last, onModel, onInstructions }: {
  chat: Chat | null;
  /** The model the picker shows: the open chat's, or, with no chat open, the one a chat made now would get (demo D1). */
  modelId: string;
  models: ModelInfo[];
  overview: Overview | null;
  live: Live;
  /** A reply is being written: this window's (`live.busy`) or one the stored chat still shows as streaming (R36d). */
  busy: boolean;
  last: SavedStats | null;
  onModel: (modelId: string) => void;
  /** Keeps the open chat's instructions (empty text takes them away). */
  onInstructions: (text: string) => void;
}) {
  const noModel = !models.some((m) => m.runnable);
  const current = models.find((m) => m.id === modelId);
  const e = overview?.engine;
  const engine = !chat ? "—" : e?.model_id === chat.model_id ? (e?.state ?? "—") : e?.state === "starting" ? "switching" : "loads when you start typing";
  const stats = live.stats ?? last;
  const ctx = current?.ctx_engine ?? 4096;
  const used = stats?.prompt_tokens != null ? stats.prompt_tokens + (stats.completion_tokens ?? 0) : null;
  return (
    <aside className="col right">
      <div className="section">
        <span className="cap">MODEL</span>
        <select aria-label="model" value={modelId} disabled={busy || noModel} onChange={(ev) => onModel(ev.target.value)}>
          {noModel && <option value="">no model</option>}
          {!noModel && models.map((m) => (
            <option key={m.id} value={m.id} disabled={!m.runnable} title={m.reason ?? ""}>
              {m.name}{m.is_default ? " (default)" : ""}{m.runnable ? "" : " (can't run)"}
            </option>
          ))}
        </select>
        <div className="fact"><span className="k">engine</span><span className="v">{engine}</span></div>
        {current?.system_source && (
          <div className="fact"><span className="k">system prompt</span><span className="v">from {current.system_source}</span></div>
        )}
      </div>
      {chat && <Instructions chat={chat} model={models.find((m) => m.id === chat.model_id)} onSave={onInstructions} />}
      <div className="section">
        <span className="cap">LAST REPLY</span>
        <div className="fact"><span className="k">first token</span><span className="v num">{secs(stats?.ttft_ms)}</span></div>
        <div className="fact"><span className="k">speed</span>
          <span className="v num">{stats?.tokens_per_s != null ? `${stats.tokens_per_s.toFixed(1)} tok/s` : "—"}</span></div>
        <div className="fact"><span className="k">tokens in · out</span>
          <span className="v num">{stats?.prompt_tokens ?? "—"} · {stats?.completion_tokens ?? "—"}</span></div>
        <div className="fact"><span className="k">total</span><span className="v num">{secs(stats?.total_ms)}</span></div>
      </div>
      <div className="section">
        <span className="cap">CONTEXT</span>
        <div className="bar" aria-label="context used">
          <i style={{ width: `${Math.min(100, ((used ?? 0) / ctx) * 100)}%` }} />
        </div>
        <div className="fact"><span className="k">last request</span><span className="v num">{used ?? "—"} / {commas(ctx)}</span></div>
        <span className="mono dim" style={{ fontSize: 10.5, lineHeight: 1.5 }}>
          Each turn sends the last ~1,500 tokens of the chat. The engine re-reads them on every turn until it keeps
          a cache between turns, so more history means a longer wait for the first word.
        </span>
      </div>
    </aside>
  );
}
