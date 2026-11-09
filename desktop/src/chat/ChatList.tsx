import { useEffect, useRef, useState } from "react";
import type { Chat } from "../ipc/bindings/Chat";
import type { ModelInfo } from "../ipc/bindings/ModelInfo";

/** The chats column: the list (or what a search found in it), the search box, and on the open chat RENAME and DELETE.
 *  `chats` is what to show; `total` is how many chats there are, so that an empty search says what it searched for and a
 *  list with no chat at all says that instead. */
export function ChatList({ chats, total, models, activeId, busy, query, onQuery, onSelect, onNew, onRename, onDelete }: {
  chats: Chat[];
  total: number;
  models: ModelInfo[];
  activeId: string | null;
  /** A reply is being written in the open chat: it cannot be deleted now (the host would refuse). */
  busy: boolean;
  query: string;
  onQuery: (query: string) => void;
  onSelect: (id: string) => void;
  onNew: () => void;
  onRename: (id: string, name: string) => void;
  onDelete: (id: string) => void;
}) {
  return (
    <nav className="col left">
      <div className="head">
        <span className="title">Chats</span>
        <button className="link" style={{ marginLeft: "auto" }} onClick={onNew}>
          + NEW
        </button>
      </div>
      {total > 0 && (
        <div className="chat-search">
          <input
            type="search"
            aria-label="search chats"
            placeholder="Search chats"
            value={query}
            autoComplete="off"
            spellCheck={false}
            onChange={(e) => onQuery(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Escape") {
                e.preventDefault();
                onQuery("");
              }
            }}
          />
        </div>
      )}
      <div className="scroll">
        {total === 0 && <div className="dim mono" style={{ padding: 20, fontSize: 11 }}>No chats yet.</div>}
        {total > 0 && chats.length === 0 && (
          <div className="dim mono" style={{ padding: 20, fontSize: 11 }}>No chat has “{query.trim()}”.</div>
        )}
        {chats.map((c) => (
          <ChatItem
            key={c.id}
            chat={c}
            model={models.find((m) => m.id === c.model_id)?.name ?? "missing model"}
            selected={c.id === activeId}
            busy={busy}
            onSelect={onSelect}
            onRename={onRename}
            onDelete={onDelete}
          />
        ))}
      </div>
    </nav>
  );
}

/** One chat in the list. The open one shows RENAME and DELETE under its name: RENAME turns the name into a box (Enter or
 *  leaving the box keeps what was typed, Escape keeps the old name), DELETE asks first. Moving to another chat drops both. */
function ChatItem({ chat, model, selected, busy, onSelect, onRename, onDelete }: {
  chat: Chat;
  model: string;
  selected: boolean;
  busy: boolean;
  onSelect: (id: string) => void;
  onRename: (id: string, name: string) => void;
  onDelete: (id: string) => void;
}) {
  const [mode, setMode] = useState<"view" | "rename" | "confirm">("view");
  // A rename ends once: Enter, Escape and the box losing the focus as it goes would otherwise each end it.
  const ended = useRef(false);
  useEffect(() => {
    if (!selected) setMode("view");
  }, [selected]);

  const endRename = (typed: string | null) => {
    if (ended.current) return;
    ended.current = true;
    setMode("view");
    const name = typed?.trim() ?? "";
    if (name !== "" && name !== chat.title) onRename(chat.id, name);
  };

  return (
    <div className={`chat-item ${selected ? "selected" : ""}`}>
      {mode === "rename" ? (
        <input
          className="chat-name"
          aria-label="chat name"
          defaultValue={chat.title}
          autoFocus
          spellCheck={false}
          onFocus={(e) => e.currentTarget.select()}
          onKeyDown={(e) => {
            if (e.key === "Enter" && !e.nativeEvent.isComposing) {
              e.preventDefault();
              endRename(e.currentTarget.value);
            } else if (e.key === "Escape") {
              e.preventDefault();
              endRename(null);
            }
          }}
          onBlur={(e) => endRename(e.currentTarget.value)}
        />
      ) : (
        <button className="chat-pick" aria-current={selected} onClick={() => onSelect(chat.id)}>
          <span className="ell">{chat.title || "New chat"}</span>
          <span className="cap ell">{model}</span>
        </button>
      )}
      {selected && mode === "view" && (
        <div className="chat-actions">
          <button
            className="link"
            onClick={() => {
              ended.current = false;
              setMode("rename");
            }}
          >
            RENAME
          </button>
          <button className="link" disabled={busy} title={busy ? "stop the reply first" : undefined} onClick={() => setMode("confirm")}>
            DELETE
          </button>
        </div>
      )}
      {selected && mode === "confirm" && (
        <div className="chat-actions">
          <span className="cap">DELETE THIS CHAT?</span>
          <button
            className="link danger"
            onClick={() => {
              setMode("view");
              onDelete(chat.id);
            }}
          >
            YES, DELETE
          </button>
          <button className="link" onClick={() => setMode("view")}>
            NO
          </button>
        </div>
      )}
    </div>
  );
}
