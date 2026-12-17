export const SUPERAGENT_FOLLOW_ID = "superagent";

function text(value) {
  return typeof value === "string" ? value.trim() : "";
}

/**
 * Converts the Rust follow snapshot into rows shaped like Agent bus sessions.
 * The Rust side already orders the summary card first and preserves the
 * remote waiting-first ticket order; keep that order verbatim.
 */
export function superagentFollowRows(snapshot) {
  if (!snapshot || typeof snapshot !== "object") return [];
  const source = Array.isArray(snapshot.rows) && snapshot.rows.length > 0
    ? snapshot.rows
    : Array.isArray(snapshot.sessions)
      ? snapshot.sessions.map((row) => ({
        id: row?.id,
        name: row?.title,
        displayTitle: row?.title,
        summary: row?.content,
        displayContent: row?.content,
        state: row?.state,
        statusUpdatedAt: 0,
        lastModified: 0,
        transitionRevision: row?.transitionRevision,
      }))
      : [];
  return source
    .map((row) => {
      const id = text(row?.id);
      const title = text(row?.displayTitle) || text(row?.name) || text(row?.title);
      const content = text(row?.displayContent) || text(row?.summary) || text(row?.content);
      return {
        id,
        name: text(row?.name) || title,
        displayTitle: title,
        summary: text(row?.summary) || content,
        displayContent: content,
        state: text(row?.state).toLowerCase(),
        statusUpdatedAt: Number(row?.statusUpdatedAt) || Number(row?.lastModified) || 0,
        lastModified: Number(row?.lastModified) || Number(row?.statusUpdatedAt) || 0,
        transitionRevision: Number(row?.transitionRevision) || 0,
      };
    })
    .filter((row) => row.id);
}
