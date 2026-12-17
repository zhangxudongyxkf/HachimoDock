//! Client-side provider for dsh-superagent tickets, fetched over SSH.
//!
//! The remote helper is a read-only script that prints one JSON object; this
//! provider projects its open tickets into bounded `widget/data` rows. The
//! device only receives rows, never the SSH command or its output.
use crate::widget_data::{bounded_text, DataRow, DataSnapshot, MAX_ROWS};
use serde::Deserialize;
use serde_json::{json, Value};
use std::{
    collections::BTreeMap,
    path::PathBuf,
    process::{Command, Stdio},
    sync::{Mutex, OnceLock},
    time::{Duration, Instant},
};

const SOURCE: &str = "superagent.tickets";
const TTL_MS: u32 = 45_000;
const FETCH_EVERY: Duration = Duration::from_secs(20);
const SSH_TIMEOUT: Duration = Duration::from_secs(12);
const DEFAULT_HOST: &str = "zxd-hmagent";
const DEFAULT_COMMAND: &str = "python3 /home/zxd/bin/dsh-tickets.py";

static CACHE: OnceLock<Mutex<Option<(Instant, DataSnapshot)>>> = OnceLock::new();
static RAW: OnceLock<Mutex<Option<(Instant, Value)>>> = OnceLock::new();
static SESSION_REVS: OnceLock<Mutex<BTreeMap<String, (String, u64)>>> = OnceLock::new();

fn cache() -> &'static Mutex<Option<(Instant, DataSnapshot)>> {
    CACHE.get_or_init(Default::default)
}

fn raw_cache() -> &'static Mutex<Option<(Instant, Value)>> {
    RAW.get_or_init(Default::default)
}

fn session_revs() -> &'static Mutex<BTreeMap<String, (String, u64)>> {
    SESSION_REVS.get_or_init(Default::default)
}

/// Starts the background fetcher. It never blocks the UI or the 2s publisher.
pub fn start() {
    let _ = std::thread::Builder::new()
        .name("superagent-fetch".into())
        .spawn(|| loop {
            let data = fetch();
            if let Ok(mut slot) = cache().lock() {
                *slot = Some((Instant::now(), data));
            }
            std::thread::sleep(FETCH_EVERY);
        });
}

/// Latest cached snapshot; a stale cache is reported as expired instead of
/// pretending the old rows are current.
pub fn snapshot() -> DataSnapshot {
    match cache().lock().ok().and_then(|slot| slot.clone()) {
        Some((at, mut data)) => {
            if at.elapsed() > Duration::from_millis(TTL_MS.into()) {
                data.status = "error".into();
                data.message = "工单数据已过期".into();
            }
            data
        }
        None => empty("正在读取工单"),
    }
}

/// Synchronous fetch used by the PC preview and the device `data.refresh`
/// action. Returns the cached snapshot if SSH fails.
pub fn refresh() -> DataSnapshot {
    let data = fetch();
    if let Ok(mut slot) = cache().lock() {
        *slot = Some((Instant::now(), data.clone()));
    }
    data
}

/// Values consumed by the declarative A-layout composition source
/// (`local-telemetry:superagent.tickets`). This is the same projection the
/// legacy Python formatter used; it needs no selected file or plugin grant.
pub fn values() -> Value {
    match raw_cache().lock().ok().and_then(|slot| slot.clone()) {
        Some((at, doc)) if at.elapsed() <= Duration::from_millis(TTL_MS.into()) => {
            compute_values(&doc)
        }
        _ => empty_values(),
    }
}

pub fn refresh_values() -> Value {
    let _ = refresh();
    values()
}

/// Main-screen follow target projection. One summary row plus up to seven
/// open tickets, ordered by the remote helper (waiting first). The device
/// receives normal `session/current` rows with agent id `superagent`.
pub fn follow_snapshot() -> Value {
    let raw = raw_cache().lock().ok().and_then(|slot| slot.clone());
    let doc = raw
        .filter(|(at, _)| at.elapsed() <= Duration::from_millis(TTL_MS.into()))
        .map(|(_, doc)| doc);
    let doc = doc.as_ref().filter(|doc| doc["ok"].as_bool() == Some(true));
    build_follow_snapshot(doc)
}

#[derive(Clone)]
struct FollowSession {
    id: String,
    title: String,
    content: String,
    state: &'static str,
    updated_ms: u64,
}

fn build_follow_snapshot(doc: Option<&Value>) -> Value {
    let available = doc.is_some_and(|doc| doc["ok"].as_bool() == Some(true));
    let mut tickets: Vec<FollowSession> = Vec::new();
    if let Some(doc) = doc {
        if let Some(items) = doc["items"].as_array() {
            for item in items.iter().take(7) {
                let stage = item["stage"].as_str().unwrap_or("");
                if stage == "ended" {
                    continue;
                }
                let item_id = item["id"].as_str().unwrap_or("").trim();
                if item_id.is_empty() {
                    continue;
                }
                let action = item["action"].as_str().unwrap_or("");
                let at = item["updatedAt"].as_str().unwrap_or("");
                let mut content = stage_label(stage, action).to_string();
                let time = local_time(at);
                if !time.is_empty() {
                    content.push_str(" · 更新 ");
                    content.push_str(&time);
                }
                let raw_title = item["title"].as_str().unwrap_or("").trim();
                tickets.push(FollowSession {
                    id: clip(&format!("ticket:{item_id}"), 120),
                    title: clip(
                        if raw_title.is_empty() {
                            "未命名工单"
                        } else {
                            raw_title
                        },
                        191,
                    ),
                    content: clip(&content, 383),
                    state: match stage {
                        "person" => "waiting_user",
                        "working" => "working",
                        _ => "idle",
                    },
                    updated_ms: rfc3339_millis(at),
                });
            }
        }
    }

    let latest_ticket = tickets.iter().map(|ticket| ticket.updated_ms).max().unwrap_or(0);
    let summary = if available {
        let doc = doc.expect("checked available");
        let paused = doc["paused"].as_bool() == Some(true);
        let waiting = doc["waiting"].as_i64().unwrap_or(0).max(0);
        let running = doc["running"].as_i64().unwrap_or(0).max(0);
        let queued = doc["queued"].as_i64().unwrap_or(0).max(0);
        let accepted = doc["accepted"].as_i64().unwrap_or(0).max(0);
        let ended24 = doc["ended24"].as_i64().unwrap_or(0).max(0);
        let worker_error = doc["worker"].as_str() == Some("error");
        let word = if paused {
            "已暂停"
        } else if running > 0 {
            "执行中"
        } else if queued > 0 {
            "排队中"
        } else {
            "空闲"
        };
        let mut content = format!(
            "{word} · 运行 {running} · 排队 {queued} · 24h 接单 {accepted} · 结束 {ended24}"
        );
        if worker_error {
            content.push_str(" · 异常");
        }
        FollowSession {
            id: "summary".into(),
            title: clip(&format!("超级工单 · 待处理 {waiting}"), 191),
            content: clip(&content, 383),
            state: if paused {
                "idle"
            } else if waiting > 0 {
                "waiting_user"
            } else if running > 0 || queued > 0 {
                "working"
            } else {
                "idle"
            },
            updated_ms: latest_ticket,
        }
    } else {
        FollowSession {
            id: "summary".into(),
            title: "超级工单 · 等待数据".into(),
            content: "等待数据".into(),
            state: "idle",
            updated_ms: 0,
        }
    };

    let mut sessions = Vec::with_capacity(tickets.len() + 1);
    sessions.push(summary);
    sessions.extend(tickets);

    let mut guard = session_revs().lock().ok();
    let mut next_revs = BTreeMap::new();
    let mut device_sessions = Vec::with_capacity(sessions.len());
    let mut rows = Vec::with_capacity(sessions.len());
    let mut active_ids = Vec::new();
    let first_title = sessions.first().map(|session| session.title.clone()).unwrap_or_default();
    for session in sessions {
        let fingerprint = format!(
            "{}\u{1f}{}\u{1f}{}",
            session.title, session.content, session.state
        );
        let previous = guard.as_ref().and_then(|map| map.get(&session.id));
        let revision = match previous {
            Some((seen, revision)) if *seen == fingerprint => *revision,
            Some((_, revision)) => revision.saturating_add(1).max(1),
            None => 1,
        };
        next_revs.insert(session.id.clone(), (fingerprint, revision));
        if matches!(
            session.state,
            "waiting_user" | "working" | "thinking" | "tool_running" | "speaking"
        ) {
            active_ids.push(session.id.clone());
        }
        device_sessions.push(json!({
            "id": session.id,
            "title": session.title,
            "content": session.content,
            "state": session.state,
            "transitionRevision": revision,
            "terminalRemainingMs": 0,
        }));
        rows.push(json!({
            "id": session.id,
            "name": session.title,
            "displayTitle": session.title,
            "summary": session.content,
            "displayContent": session.content,
            "state": session.state,
            "statusUpdatedAt": session.updated_ms,
            "lastModified": session.updated_ms,
            "transitionRevision": revision,
        }));
    }
    if let Some(map) = guard.as_mut() {
        **map = next_revs;
    }

    json!({
        "agentId": "superagent",
        "sessionId": "auto",
        "title": first_title,
        "count": device_sessions.len(),
        "index": if device_sessions.is_empty() { 0 } else { 1 },
        "displayEnabled": true,
        "sessions": device_sessions,
        "activeSessionIds": active_ids,
        "rows": rows,
    })
}

fn rfc3339_millis(value: &str) -> u64 {
    chrono::DateTime::parse_from_rfc3339(value)
        .map(|at| at.timestamp_millis().max(0) as u64)
        .unwrap_or(0)
}

fn empty_values() -> Value {
    json!({
        "waiting": 0,
        "status": "等待数据",
        "info": "",
        "t0": "等待数据",
        "t1": "",
        "t2": "",
        "t3": "",
    })
}

fn compute_values(doc: &Value) -> Value {
    let ok = doc["ok"].as_bool() == Some(true);
    let paused = doc["paused"].as_bool() == Some(true);
    let waiting = doc["waiting"].as_i64().unwrap_or(0).max(0);
    let running = doc["running"].as_i64().unwrap_or(0).max(0);
    let queued = doc["queued"].as_i64().unwrap_or(0).max(0);
    let accepted = doc["accepted"].as_i64().unwrap_or(0).max(0);
    let ended24 = doc["ended24"].as_i64().unwrap_or(0).max(0);
    let fetched = doc["fetchedText"].as_str().unwrap_or("");
    let worker_error = doc["worker"].as_str() == Some("error");

    let status = if !ok {
        "未连接".to_string()
    } else if paused {
        "已暂停".to_string()
    } else {
        let word = if running > 0 {
            "执行中"
        } else if queued > 0 {
            "排队中"
        } else {
            "空闲"
        };
        let mut text = format!("{word} · 运行 {running} · 排队 {queued}");
        if worker_error {
            text.push_str(" · 异常");
        }
        text
    };

    let mut info = if ok {
        format!("24h 接单 {accepted} · 结束 {ended24}")
    } else {
        "未连接".to_string()
    };
    if !fetched.is_empty() {
        info.push_str(&format!(" · 更新 {fetched}"));
    }

    let mut titles: Vec<String> = Vec::new();
    if let Some(items) = doc["items"].as_array() {
        for item in items.iter().take(4) {
            if !item.is_object() {
                continue;
            }
            let label = action_label(
                item["action"].as_str().unwrap_or(""),
                item["stage"].as_str().unwrap_or(""),
            );
            let body = clip(item["title"].as_str().unwrap_or(""), 54);
            if body.is_empty() {
                titles.push(label.to_string());
            } else {
                titles.push(format!("{label}｜{body}"));
            }
        }
    }
    if titles.is_empty() && ok {
        titles.push("暂无待处理工单".to_string());
    }
    while titles.len() < 4 {
        titles.push("没有更多工单".to_string());
    }

    json!({
        "waiting": waiting,
        "status": clip(&status, 63),
        "info": clip(&info, 63),
        "t0": clip(&titles[0], 63),
        "t1": clip(&titles[1], 63),
        "t2": clip(&titles[2], 63),
        "t3": clip(&titles[3], 63),
    })
}

fn clip(text: &str, limit: usize) -> String {
    if text.len() <= limit {
        return text.to_string();
    }
    let budget = limit.saturating_sub(3);
    let mut end = budget.min(text.len());
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    format!("{}…", text[..end].trim_end())
}

fn fetch() -> DataSnapshot {
    let cfg = config();
    match run_ssh(&cfg.host, &cfg.command) {
        Ok(text) => match serde_json::from_str::<Value>(&text) {
            Ok(mut value) => {
                add_timestamps(&mut value);
                if let Ok(mut slot) = raw_cache().lock() {
                    *slot = Some((Instant::now(), value.clone()));
                }
                match serde_json::from_value::<Remote>(value) {
                    Ok(remote) => build(remote),
                    Err(_) => error("工单数据格式不正确"),
                }
            }
            Err(_) => error("工单数据格式不正确"),
        },
        Err(message) => error(&message),
    }
}

fn add_timestamps(value: &mut Value) {
    let Some(object) = value.as_object_mut() else { return };
    let stamp = chrono::Local::now().format("%m-%d %H:%M").to_string();
    object.insert("fetchedText".into(), Value::String(stamp));
    if let Some(at) = object.get("currentUpdatedAt").and_then(|value| value.as_str()) {
        if let Ok(parsed) = chrono::DateTime::parse_from_rfc3339(at) {
            object.insert(
                "currentUpdatedText".into(),
                Value::String(
                    parsed
                        .with_timezone(&chrono::Local)
                        .format("%m-%d %H:%M")
                        .to_string(),
                ),
            );
        }
    }
}

fn build(remote: Remote) -> DataSnapshot {
    let rows: Vec<DataRow> = remote.items.iter().take(MAX_ROWS).map(row).collect();
    let (status, message) = if !remote.ok {
        ("error", "superagent 取数失败".to_string())
    } else if rows.is_empty() {
        (
            "empty",
            format!(
                "{} 待处理 · 接单 {} · 结束 {}",
                remote.waiting.max(0),
                remote.accepted.max(0),
                remote.ended24.max(0)
            ),
        )
    } else {
        ("ok", String::new())
    };
    DataSnapshot {
        schema: 1,
        date: today(),
        source: SOURCE.into(),
        ttl_ms: TTL_MS,
        status: status.into(),
        message,
        rows,
    }
}

fn row(item: &Item) -> DataRow {
    DataRow {
        id: bounded_text(&item.id, 63),
        label: bounded_text(&item.title, 36),
        value: bounded_text(action_label(&item.action, &item.stage), 24),
        detail: bounded_text(&local_time(&item.updated_at), 24),
        meta: bounded_text(stage_label(&item.stage, &item.action), 63),
        tone: tone(&item.stage, &item.action),
    }
}

fn action_label(action: &str, stage: &str) -> &'static str {
    if stage == "working" {
        return if action == "queued" { "排队" } else { "执行" };
    }
    if stage == "idle" {
        return "空闲";
    }
    match action {
        "review" => "审核",
        "answer" => "回答",
        "delivery" => "确认",
        "blocked" => "阻塞",
        "failed" => "失败",
        _ => "待办",
    }
}

fn stage_label(stage: &str, action: &str) -> &'static str {
    if stage == "working" {
        return if action == "queued" { "排队中" } else { "执行中" };
    }
    if stage == "idle" {
        return "空闲";
    }
    match action {
        "review" => "待你审核",
        "answer" => "待你回答",
        "delivery" => "待你确认",
        "blocked" => "已阻塞",
        "failed" => "失败",
        _ => "待人工",
    }
}

fn tone(stage: &str, action: &str) -> i8 {
    if action == "blocked" || action == "failed" {
        return -1;
    }
    if stage == "working" {
        return 1;
    }
    0
}

fn local_time(value: &str) -> String {
    chrono::DateTime::parse_from_rfc3339(value)
        .map(|at| at.with_timezone(&chrono::Local).format("%m-%d %H:%M").to_string())
        .unwrap_or_default()
}

fn today() -> String {
    chrono::Local::now().format("%Y-%m-%d").to_string()
}

fn empty(message: &str) -> DataSnapshot {
    DataSnapshot {
        schema: 1,
        date: today(),
        source: SOURCE.into(),
        ttl_ms: TTL_MS,
        status: "empty".into(),
        message: message.into(),
        rows: Vec::new(),
    }
}

fn error(message: &str) -> DataSnapshot {
    DataSnapshot {
        schema: 1,
        date: today(),
        source: SOURCE.into(),
        ttl_ms: TTL_MS,
        status: "error".into(),
        message: message.into(),
        rows: Vec::new(),
    }
}

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
struct Remote {
    #[serde(default)]
    ok: bool,
    #[serde(default)]
    waiting: i64,
    #[serde(default)]
    accepted: i64,
    #[serde(default)]
    ended24: i64,
    #[serde(default)]
    items: Vec<Item>,
}

#[derive(Debug, Deserialize)]
#[serde(rename_all = "camelCase")]
struct Item {
    #[serde(default)]
    id: String,
    #[serde(default)]
    title: String,
    #[serde(default)]
    action: String,
    #[serde(default)]
    stage: String,
    #[serde(default)]
    updated_at: String,
}

struct Config {
    host: String,
    command: String,
}

fn config() -> Config {
    let mut cfg = Config {
        host: DEFAULT_HOST.into(),
        command: DEFAULT_COMMAND.into(),
    };
    let Some(path) = config_path() else {
        return cfg;
    };
    let Ok(text) = std::fs::read_to_string(path) else {
        return cfg;
    };
    let Ok(value) = serde_json::from_str::<serde_json::Value>(&text) else {
        return cfg;
    };
    if let Some(host) = value["host"].as_str().filter(|host| valid_host(host)) {
        cfg.host = host.to_string();
    }
    if let Some(command) = value["command"]
        .as_str()
        .filter(|command| valid_command(command))
    {
        cfg.command = command.to_string();
    }
    cfg
}

fn valid_host(host: &str) -> bool {
    !host.is_empty()
        && host.len() <= 200
        && host
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || b"._-@:".contains(&byte))
}

fn valid_command(command: &str) -> bool {
    !command.is_empty() && command.len() <= 400 && !command.contains('\0')
}

fn config_path() -> Option<PathBuf> {
    #[cfg(windows)]
    {
        std::env::var_os("LOCALAPPDATA")
            .map(|path| PathBuf::from(path).join("HachimoDockSuperagent").join("provider.json"))
    }
    #[cfg(target_os = "macos")]
    {
        std::env::var_os("HOME").map(|path| {
            PathBuf::from(path)
                .join("Library/Application Support/HachimoDock")
                .join("superagent.json")
        })
    }
    #[cfg(all(unix, not(target_os = "macos")))]
    {
        std::env::var_os("XDG_CONFIG_HOME")
            .map(|path| PathBuf::from(path).join("hachimo").join("superagent.json"))
            .or_else(|| {
                std::env::var_os("HOME")
                    .map(|path| PathBuf::from(path).join(".config/hachimo/superagent.json"))
            })
    }
    #[cfg(not(any(windows, unix)))]
    {
        None
    }
}

fn run_ssh(host: &str, command: &str) -> Result<String, String> {
    if !valid_host(host) || !valid_command(command) {
        return Err("取数配置无效".into());
    }
    let ssh_binary = ssh_binary();
    let mut ssh = Command::new(ssh_binary);
    ssh.arg("-o")
        .arg("BatchMode=yes")
        .arg("-o")
        .arg("ConnectTimeout=8")
        .arg(host)
        .arg(command)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        ssh.creation_flags(0x0800_0000);
    }
    let mut child = ssh.spawn().map_err(|_| "无法启动 ssh".to_string())?;
    let deadline = Instant::now() + SSH_TIMEOUT;
    loop {
        match child.try_wait() {
            Ok(Some(_)) => break,
            Ok(None) if Instant::now() >= deadline => {
                let _ = child.kill();
                let _ = child.wait();
                return Err("ssh 超时".into());
            }
            Ok(None) => std::thread::sleep(Duration::from_millis(50)),
            Err(_) => return Err("ssh 状态不可用".into()),
        }
    }
    let mut text = String::new();
    if let Some(stdout) = child.stdout.take() {
        use std::io::Read;
        let _ = stdout.take(64 * 1024).read_to_string(&mut text);
    }
    if text.trim().is_empty() {
        return Err("ssh 没有返回数据".into());
    }
    Ok(text)
}

fn ssh_binary() -> PathBuf {
    #[cfg(windows)]
    {
        if let Some(windir) = std::env::var_os("WINDIR") {
            let candidate = PathBuf::from(windir).join("System32").join("OpenSSH").join("ssh.exe");
            if candidate.is_file() {
                return candidate;
            }
        }
    }
    PathBuf::from("ssh")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn projects_rows_with_bounded_fields() {
        let remote: Remote = serde_json::from_str(
            r#"{"ok":true,"waiting":1,"accepted":2,"ended24":3,"items":[
                {"id":"abc","title":"梳理记忆模块：核心能力与目标、技术方案细节、关键指标与数据集",
                 "action":"review","stage":"person","updatedAt":"2026-12-14T08:45:22.529Z"},
                {"id":"def","title":"执行中的工单","action":"","stage":"working",
                 "updatedAt":"2026-12-14T09:00:00Z"}]}"#,
        )
        .unwrap();
        let data = build(remote);
        assert_eq!(data.status, "ok");
        assert_eq!(data.rows.len(), 2);
        assert_eq!(data.rows[0].value, "审核");
        assert_eq!(data.rows[0].meta, "待你审核");
        assert!(data.rows[0].label.len() <= 36);
        assert_eq!(data.rows[1].value, "执行");
        assert_eq!(data.rows[1].tone, 1);
    }

    #[test]
    fn empty_and_error_states_are_explicit() {
        let data = build(Remote {
            ok: true,
            waiting: 0,
            accepted: 2,
            ended24: 3,
            items: Vec::new(),
        });
        assert_eq!(data.status, "empty");
        assert!(data.message.contains("接单 2"));
        assert!(error("ssh 超时").message.contains("超时"));
    }

    #[test]
    fn rejects_unsafe_hosts_and_commands() {
        assert!(valid_host("zxd-hmagent"));
        assert!(!valid_host("a b"));
        assert!(!valid_host(""));
        assert!(valid_command("python3 /home/zxd/bin/dsh-tickets.py"));
        assert!(!valid_command(""));
    }

    #[test]
    fn follow_snapshot_keeps_summary_first_and_maps_ticket_states() {
        let doc = json!({
            "ok": true,
            "waiting": 2,
            "running": 1,
            "queued": 1,
            "accepted": 5,
            "ended24": 7,
            "paused": false,
            "worker": "ok",
            "items": [
                {"id": "a", "title": "待审核", "action": "review", "stage": "person",
                 "updatedAt": "2026-12-16T09:20:00Z"},
                {"id": "b", "title": "执行中", "action": "", "stage": "working",
                 "updatedAt": "2026-12-16T09:10:00Z"},
                {"id": "c", "title": "空闲", "action": "", "stage": "idle",
                 "updatedAt": "2026-12-16T09:00:00Z"},
                {"id": "d", "title": "结束", "action": "", "stage": "ended",
                 "updatedAt": "2026-12-16T08:00:00Z"}
            ]
        });
        let snapshot = build_follow_snapshot(Some(&doc));
        let sessions = snapshot["sessions"].as_array().unwrap();
        assert_eq!(sessions.len(), 4);
        assert_eq!(sessions[0]["id"], "summary");
        assert_eq!(sessions[0]["state"], "waiting_user");
        assert!(sessions[0]["title"].as_str().unwrap().contains("待处理 2"));
        assert!(sessions[0]["content"].as_str().unwrap().contains("24h 接单 5 · 结束 7"));
        assert_eq!(sessions[1]["id"], "ticket:a");
        assert_eq!(sessions[1]["state"], "waiting_user");
        assert_eq!(sessions[2]["state"], "working");
        assert_eq!(sessions[3]["state"], "idle");
        assert_eq!(snapshot["activeSessionIds"].as_array().unwrap().len(), 3);
        let rows = snapshot["rows"].as_array().unwrap();
        assert_eq!(rows[0]["displayTitle"], sessions[0]["title"]);
        assert_eq!(rows[1]["displayContent"], sessions[1]["content"]);
    }

    #[test]
    fn follow_snapshot_without_data_stays_on_a_waiting_summary() {
        let snapshot = build_follow_snapshot(None);
        let sessions = snapshot["sessions"].as_array().unwrap();
        assert_eq!(sessions.len(), 1);
        assert_eq!(sessions[0]["id"], "summary");
        assert_eq!(sessions[0]["state"], "idle");
        assert!(sessions[0]["title"].as_str().unwrap().contains("等待数据"));
        assert!(snapshot["activeSessionIds"].as_array().unwrap().is_empty());
    }
}
