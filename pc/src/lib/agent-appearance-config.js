

import linuxExclusions from "./linux-agent-exclusions.json" with { type: "json" };
import { BUILTIN_TERRIER_APPEARANCE_ID } from "./builtin-appearances.js";

export const AGENT_APPEARANCE_MAP_STORAGE_KEY = "pet-manager.agent-appearance-map";
export const ENABLED_AGENTS_STORAGE_KEY = "pet-manager.enabled-agents";
const platform = globalThis.window?.navigator?.platform || "";


const AGENT_OPTIONS = [
  {
    id: "workbuddy",
    label: "WorkBuddy",
    detail: "WorkBuddy 状态与气泡跟随；向当前可见对话追加语音草稿",
  },
  {
    id: "codex",
    label: "ChatGPT（Codex）",
    detail: "ChatGPT 客户端的 Codex 任务与状态渠道",
  },
  {
    id: "deepseek-harness",
    label: "DeepSeek Harness",
    detail: "DeepSeek Harness 桌面对话与本地桥接渠道",
  },
  {
    id: "mimocode",
    label: /linux/i.test(platform) ? "MiMoCode" : "MiMo Desktop / MiMoCode",
    detail: "跟随小米 MiMo 桌面应用和 MiMoCode 的会话状态",
  },
  {
    id: "antigravity",
    label: "Antigravity",
    detail: "跟随 Antigravity 的会话状态与气泡",
  },
  {
    id: "claude-code",
    label: "Claude",
    detail: "Claude 客户端与本地 CLI 渠道",
  },
  { id: "doubao-work", label: "豆包工作", detail: "跟随当前工作会话，长按 1 键向对话输入语音" },
  { id: "qianwen-work", label: "千问办公", detail: "跟随当前工作会话，长按 1 键向对话输入语音" },
  { id: "trae", label: "TRAE", detail: "跟随 TRAE 会话与工具状态，长按 1 键向聊天框输入语音" },
  { id: "qoder", label: "Qoder", detail: "跟随 Qoder 会话与工具状态，长按 1 键向聊天框输入语音" },
  {
    id: "cursor-agent",
    label: "Cursor",
    detail: "跟随 Cursor 会话状态；设备指令和语音通过本机 agent CLI 写入当前会话",
  },
  {
    id: "openclaw",
    label: "OpenClaw",
    detail: "OpenClaw 本地运行时渠道",
  },
  {
    id: "hermes",
    label: "Hermes Agent",
    detail: "跟随 Hermes 本地会话状态",
  },
  {
    id: "devin",
    label: "Devin",
    detail: "Devin 云端会话状态与气泡；向 Devin Desktop 当前对话追加语音草稿",
  },
  {
    id: "kiro",
    label: "Kiro",
    detail: "通过 Kiro hooks 跟随 Kiro IDE / CLI 会话状态与气泡；暂不支持语音输入",
  },
  {
    id: "opencode",
    label: "OpenCode",
    detail: "通过 OpenCode V2 事件流跟随本地或远程会话状态；暂不支持语音输入",
  },
  {
    id: "superagent",
    label: "超级工单",
    detail: "跟随远端 superagent 的待处理工单（客户端 SSH 数据源）",
    builtin: true,
  },
];

export function agentAvailableOnPlatform(id, host = platform) {
  return !/linux/i.test(host) || !linuxExclusions.includes(id);
}

export const FIXED_AGENT_OPTIONS = AGENT_OPTIONS.filter(agent => agentAvailableOnPlatform(agent.id));

export function loadEnabledAgents() {
  try {
    const raw = localStorage.getItem(ENABLED_AGENTS_STORAGE_KEY);
    if (raw) return toMultiAgentSet(JSON.parse(raw));
  } catch {}
  return null;
}

export function saveEnabledAgents(set) {
  localStorage.setItem(ENABLED_AGENTS_STORAGE_KEY, JSON.stringify([...set]));
}

export function normalizeDetectedAgents(agents = []) {
  const detectedById = new Map((agents || []).map((agent) => [agent.id, agent]));
  return FIXED_AGENT_OPTIONS.map((option) => {
    const detected = detectedById.get(option.id);
    return {
      ...option,
      ...(detected || {}),
      // Keep product-facing names stable even when an older bridge scan is cached.
      label: option.label,
      detail: detected?.detail || option.detail,
      detected: option.builtin === true || Boolean(detected?.detected),
    };
  });
}

export function toSingleAgentSet(value) {
  const values = typeof value === "string" ? [value] : Array.isArray(value) ? value : [...(value || [])];
  const first = values[0];
  return first ? new Set([first]) : new Set();
}

// Multi-Agent focus keeps every enabled Agent in insertion order. The first
// entry remains the focused Agent for the existing single-focus UI.
export function toMultiAgentSet(value) {
  const values = typeof value === "string" ? [value] : Array.isArray(value) ? value : [...(value || [])];
  return new Set(values.map((id) => String(id || "").trim()).filter(id => id && agentAvailableOnPlatform(id)));
}

export function pickFirstDetectedAgentId(agents = [], preferredAgentId = "") {
  if (preferredAgentId) {
    const preferred = agents.find(
      (agent) => agent.id === preferredAgentId && agent.detected && agentAvailableOnPlatform(agent.id),
    );
    if (preferred) return preferred.id;
  }
  return agents.find(
    (agent) => agent.detected && !agent.builtin && agentAvailableOnPlatform(agent.id),
  )?.id || "";
}

export function defaultAgentAppearanceMap(records = []) {
  const defaultAppearance =
    records.find((record) => record.id === BUILTIN_TERRIER_APPEARANCE_ID) || records[0];
  if (!defaultAppearance) return {};
  return Object.fromEntries(FIXED_AGENT_OPTIONS.map((agent) => [agent.id, defaultAppearance.id]));
}

export function sanitizeAgentAppearanceMap(map, records = []) {
  const validAppearanceIds = new Set(records.map((record) => record.id));
  const validAgentIds = new Set(FIXED_AGENT_OPTIONS.map((agent) => agent.id));
  const validEntries = Object.entries(map || {}).filter(
    ([agentId, appearanceId]) =>
      validAgentIds.has(agentId) &&
      typeof appearanceId === "string" &&
      validAppearanceIds.has(appearanceId),
  );
  return Object.fromEntries(validEntries);
}

export function loadAgentAppearanceMap(records = []) {
  try {
    const raw = localStorage.getItem(AGENT_APPEARANCE_MAP_STORAGE_KEY);
    if (raw) {
      const parsed = JSON.parse(raw);
      if (parsed && typeof parsed === "object" && !Array.isArray(parsed)) {
        return sanitizeAgentAppearanceMap(parsed, records);
      }
    }
  } catch {}
  return defaultAgentAppearanceMap(records);
}

export function saveAgentAppearanceMap(map) {
  localStorage.setItem(AGENT_APPEARANCE_MAP_STORAGE_KEY, JSON.stringify(map));
}

export function assignedAgentIds(agentAppearanceMap, enabledAgents = null) {
  const enabled = enabledAgentIds(enabledAgents);
  if (enabled.length > 0) return enabled;
  const active = activeDesktopAssignment(agentAppearanceMap, enabledAgents);
  return active.agentId ? [active.agentId] : [];
}

export function appearanceById(records, appearanceId) {
  return records.find((record) => record.id === appearanceId) || null;
}

export function channelLabelForId(agents, agentId) {
  return agents.find((agent) => agent.id === agentId)?.label || agentId;
}

export function firstAgentIdForAppearance(agentAppearanceMap, appearanceId) {
  return Object.entries(agentAppearanceMap || {}).find(([, id]) => id === appearanceId)?.[0] || "";
}

export function enabledAgentIds(enabledAgents) {
  if (!enabledAgents) return [];
  const values = typeof enabledAgents === "string"
    ? [enabledAgents]
    : Array.isArray(enabledAgents)
      ? enabledAgents
      : [...enabledAgents];
  return [...new Set(values.map((id) => String(id || "").trim()).filter(id => id && agentAvailableOnPlatform(id)))];
}

function firstEnabledAgentId(enabledAgents) {
  return enabledAgentIds(enabledAgents)[0] || "";
}

export function activeDesktopAssignment(agentAppearanceMap, enabledAgents = null, activeAgentId = "") {
  const enabled = enabledAgentIds(enabledAgents);
  const requested = String(activeAgentId || "").trim();
  const enabledAgentId = requested && enabled.includes(requested)
    ? requested
    : firstEnabledAgentId(enabledAgents);
  if (enabledAgentId) {
    return {
      agentId: enabledAgentId,
      appearanceId: agentAppearanceMap?.[enabledAgentId] || BUILTIN_TERRIER_APPEARANCE_ID,
    };
  }

  const [agentId = "", appearanceId = ""] =
    Object.entries(agentAppearanceMap || {}).find(([id, appearance]) => id !== "antigravity" && Boolean(appearance)) || [];
  return { agentId, appearanceId: appearanceId || (agentId ? BUILTIN_TERRIER_APPEARANCE_ID : "") };
}

export function shouldConfirmChannelSwitch(agentAppearanceMap, nextAgentId, enabledAgents = null) {
  const currentAgentId = activeDesktopAssignment(agentAppearanceMap, enabledAgents).agentId;
  return Boolean(currentAgentId && nextAgentId && currentAgentId !== nextAgentId);
}

export function assignAppearanceToAgent(map, agentId, appearanceId) {
  const next = { ...(map || {}) };
  if (!agentId) return next;
  if (!appearanceId) {
    delete next[agentId];
    return next;
  }
  next[agentId] = appearanceId;
  return next;
}
