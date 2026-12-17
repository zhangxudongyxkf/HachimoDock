import test from "node:test";
import assert from "node:assert/strict";
import { superagentFollowRows } from "./superagent-follow.js";

test("superagent follow rows preserve summary-first ticket ordering", () => {
  const rows = superagentFollowRows({
    rows: [
      {
        id: "summary",
        name: "超级工单 · 待处理 1",
        displayTitle: "超级工单 · 待处理 1",
        summary: "空闲 · 运行 0 · 排队 0 · 24h 接单 1 · 结束 5",
        displayContent: "空闲 · 运行 0 · 排队 0 · 24h 接单 1 · 结束 5",
        state: "waiting_user",
        statusUpdatedAt: 1765900000000,
        lastModified: 1765900000000,
        transitionRevision: 3,
      },
      {
        id: "ticket:abc",
        name: "审核标题",
        summary: "待你审核 · 更新 12-16 17:20",
        state: "waiting_user",
        transitionRevision: 2,
      },
    ],
  });
  assert.deepEqual(rows.map((row) => row.id), ["summary", "ticket:abc"]);
  assert.equal(rows[0].displayTitle, "超级工单 · 待处理 1");
  assert.equal(rows[1].displayContent, "待你审核 · 更新 12-16 17:20");
  assert.equal(rows[1].transitionRevision, 2);
});

test("superagent follow rows fall back to device sessions and drop empty ids", () => {
  const rows = superagentFollowRows({
    sessions: [
      { id: "summary", title: "汇总", content: "空闲", state: "idle", transitionRevision: 4 },
      { id: "", title: "无效", content: "x", state: "idle" },
    ],
  });
  assert.equal(rows.length, 1);
  assert.equal(rows[0].id, "summary");
  assert.equal(rows[0].name, "汇总");
  assert.equal(rows[0].displayContent, "空闲");
  assert.equal(rows[0].state, "idle");
});

test("superagent follow rows tolerate missing snapshots", () => {
  assert.deepEqual(superagentFollowRows(null), []);
  assert.deepEqual(superagentFollowRows({}), []);
});
