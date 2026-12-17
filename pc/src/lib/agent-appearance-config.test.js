

import test from "node:test";
import assert from "node:assert/strict";
import {
  activeDesktopAssignment,
  assignAppearanceToAgent,
  assignedAgentIds,
  ENABLED_AGENTS_STORAGE_KEY,
  FIXED_AGENT_OPTIONS,
  loadEnabledAgents,
  normalizeDetectedAgents,
  pickFirstDetectedAgentId,
  sanitizeAgentAppearanceMap,
  shouldConfirmChannelSwitch,
  toSingleAgentSet,
} from "./agent-appearance-config.js";

function installStorage(initial = {}) {
  const values = new Map(Object.entries(initial));
  globalThis.localStorage = {
    getItem: (key) => values.get(key) || null,
    setItem: (key, value) => values.set(key, String(value)),
    removeItem: (key) => values.delete(key),
    clear: () => values.clear(),
  };
  return values;
}

test("the fixed Agent order lists WorkBuddy first and puts Antigravity after MiMo", () => {
  assert.equal(pickFirstDetectedAgentId(normalizeDetectedAgents([{id: "codex", detected: true}, {id: "workbuddy", detected: true}]), "codex"), "codex");
  assert.deepEqual(
    FIXED_AGENT_OPTIONS.map((agent) => agent.id),
    [
      "workbuddy",
      "codex",
      "deepseek-harness",
      "mimocode",
      "antigravity",
      "claude-code",
      "doubao-work",
      "qianwen-work",
      "trae",
      "qoder",
      "cursor-agent",
      "openclaw",
      "hermes",
      "devin",
      "kiro",
      "opencode",
      "superagent",
    ],
  );
  assert.deepEqual(
    FIXED_AGENT_OPTIONS.map((agent) => agent.label),
    [
      "WorkBuddy", "ChatGPT（Codex）", "DeepSeek Harness", "MiMo Desktop / MiMoCode",
      "Antigravity", "Claude", "豆包工作", "千问办公", "TRAE", "Qoder", "Cursor", "OpenClaw", "Hermes Agent", "Devin", "Kiro", "OpenCode",
      "超级工单",
    ],
  );
  assert.equal(
    FIXED_AGENT_OPTIONS.find((agent) => agent.id === "devin").detail,
    "Devin 云端会话状态与气泡；向 Devin Desktop 当前对话追加语音草稿",
  );
});

test("assignAppearanceToAgent keeps one channel bound to at most one appearance", () => {
  const next = assignAppearanceToAgent(
    {
      codex: "builtin-terrier",
    },
    "codex",
    "custom-cloud",
  );

  assert.deepEqual(next, {
    codex: "custom-cloud",
  });
});

test("assignAppearanceToAgent preserves other channel appearance settings", () => {
  const next = assignAppearanceToAgent(
    {
      codex: "builtin-terrier",
      "claude-code": "custom-cloud",
    },
    "claude-code",
    "builtin-terrier",
  );

  assert.deepEqual(next, {
    codex: "builtin-terrier",
    "claude-code": "builtin-terrier",
  });
});

test("assignAppearanceToAgent clears only the selected channel when no appearance is selected", () => {
  const next = assignAppearanceToAgent(
    {
      codex: "builtin-terrier",
      "claude-code": "custom-cloud",
    },
    "claude-code",
    "",
  );

  assert.deepEqual(next, {
    codex: "builtin-terrier",
  });
});

test("sanitizeAgentAppearanceMap keeps valid per-channel assignments", () => {
  const next = sanitizeAgentAppearanceMap(
    {
      "claude-code": "custom-cloud",
      codex: "builtin-terrier",
    },
    [{ id: "builtin-terrier" }, { id: "custom-cloud" }],
  );

  assert.deepEqual(next, {
    "claude-code": "custom-cloud",
    codex: "builtin-terrier",
  });
});

test("channel switch warnings only appear when changing the current followed channel", () => {
  const map = { codex: "builtin-terrier", "claude-code": "custom-cloud" };

  assert.deepEqual(activeDesktopAssignment(map, new Set(["claude-code"])), {
    agentId: "claude-code",
    appearanceId: "custom-cloud",
  });
  assert.equal(shouldConfirmChannelSwitch(map, "claude-code", new Set(["claude-code"])), false);
  assert.equal(shouldConfirmChannelSwitch(map, "codex", new Set(["claude-code"])), true);
  assert.deepEqual(assignedAgentIds(map, "claude-code"), ["claude-code"]);
  assert.equal(shouldConfirmChannelSwitch({}, "claude-code"), false);
});

test("loadEnabledAgents keeps legacy values to a single active channel", () => {
  installStorage({
    [ENABLED_AGENTS_STORAGE_KEY]: JSON.stringify("claude-code"),
  });

  assert.deepEqual([...loadEnabledAgents()], ["claude-code"]);
});

test("loadEnabledAgents preserves multiple enabled Agents for the PC-only focus queue", () => {
  installStorage({
    [ENABLED_AGENTS_STORAGE_KEY]: JSON.stringify(["codex", "claude-code", "codex"]),
  });

  assert.deepEqual([...loadEnabledAgents()], ["codex", "claude-code"]);
  assert.deepEqual(
    activeDesktopAssignment(
      { codex: "builtin-terrier", "claude-code": "custom-cloud" },
      new Set(["codex", "claude-code"]),
      "claude-code",
    ),
    { agentId: "claude-code", appearanceId: "custom-cloud" },
  );
});

test("normalizeDetectedAgents keeps display order across scans and marks unavailable channels", () => {
  const agents = normalizeDetectedAgents([
    { id: "devin", detected: false },
    { id: "claude-code", label: "Claude Code", detected: true, detail: "installed" },
    { id: "codex", label: "Codex", detected: true, detail: "installed" },
  ]);

  assert.deepEqual(agents.map((agent) => agent.id), FIXED_AGENT_OPTIONS.map((agent) => agent.id));
  assert.equal(agents.find((agent) => agent.id === "codex")?.detected, true);
  assert.equal(agents.find((agent) => agent.id === "codex")?.label, "ChatGPT（Codex）");
  assert.equal(agents.find((agent) => agent.id === "claude-code")?.label, "Claude");
  assert.equal(agents.find((agent) => agent.id === "openclaw")?.detected, false);
  assert.equal(agents.find((agent) => agent.id === "mimocode")?.detected, false);
});

test("toSingleAgentSet respects stored order without preferring any specific agent", () => {
  assert.deepEqual([...toSingleAgentSet(["openclaw", "codex"])], ["openclaw"]);
  assert.deepEqual([...toSingleAgentSet(["claude-code", "codex"])], ["claude-code"]);
  assert.deepEqual([...toSingleAgentSet("openclaw")], ["openclaw"]);
  assert.deepEqual([...toSingleAgentSet([])], []);
});

test("pickFirstDetectedAgentId prefers the currently followed agent when it is detected", () => {
  const agents = [
    { id: "claude-code", detected: true },
    { id: "codex", detected: true },
    { id: "openclaw", detected: true },
  ];

  assert.equal(pickFirstDetectedAgentId(agents, "openclaw"), "openclaw");
  assert.equal(pickFirstDetectedAgentId(agents, "codex"), "codex");
});

test("pickFirstDetectedAgentId falls back to first detected when followed agent is missing or undetected", () => {
  const agents = [
    { id: "claude-code", detected: false },
    { id: "codex", detected: true },
    { id: "openclaw", detected: true },
  ];

  assert.equal(pickFirstDetectedAgentId(agents, "openclaw"), "openclaw");
  assert.equal(pickFirstDetectedAgentId(agents, "claude-code"), "codex");
  assert.equal(pickFirstDetectedAgentId(agents), "codex");
  assert.equal(pickFirstDetectedAgentId([]), "");
});

test("Antigravity is available for explicit follow after detection", () => {
  const agents = normalizeDetectedAgents([{ id: "antigravity", detected: true }]);
  assert.equal(pickFirstDetectedAgentId(agents), "antigravity");
  assert.equal(pickFirstDetectedAgentId(agents, "antigravity"), "antigravity");
  assert.equal(pickFirstDetectedAgentId(normalizeDetectedAgents(), "antigravity"), "");
  assert.deepEqual(assignedAgentIds({}, "workbuddy"), ["workbuddy"]);
  assert.equal(activeDesktopAssignment({ antigravity: "fixture" }).agentId, "");
});

test("Linux excludes unavailable desktop agents and keeps native CLI channels", async () => {
  const { agentAvailableOnPlatform } = await import("./agent-appearance-config.js");
  assert.equal(agentAvailableOnPlatform("workbuddy", "Linux x86_64"), false);
  assert.equal(agentAvailableOnPlatform("qianwen-work", "Linux x86_64"), false);
  assert.equal(agentAvailableOnPlatform("qianwen-work", "MacIntel"), true);
  assert.equal(agentAvailableOnPlatform("qianwen-work", "Win32"), true);
  assert.equal(agentAvailableOnPlatform("workbuddy", "MacIntel"), true);
  assert.equal(agentAvailableOnPlatform("workbuddy", "Win32"), true);
  assert.equal(agentAvailableOnPlatform("mimocode", "Linux x86_64"), true);
});
