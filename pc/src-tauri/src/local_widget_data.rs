//! Local telemetry, todo, shared location and authorized provider snapshots.
use crate::{
    lan_agent::widget_data::{Route, Target},
    widget_data::{DataRow, DataSnapshot},
};
use std::{
    path::{Path, PathBuf},
    sync::{Mutex, OnceLock},
    time::{Duration, Instant},
};
static COMPUTER: OnceLock<Mutex<Option<(Instant, DataSnapshot)>>> = OnceLock::new();
static COMPUTER_DEMAND: Mutex<Option<Instant>> = Mutex::new(None);
const COMPUTER_STATUS_TTL_MS: u32 = 30_000;
fn cache() -> &'static Mutex<Option<(Instant, DataSnapshot)>> {
    COMPUTER.get_or_init(Default::default)
}
fn note_computer_demand() {
    if let Ok(mut guard) = COMPUTER_DEMAND.lock() {
        *guard = Some(Instant::now());
    }
}
fn computer_demand_active() -> bool {
    COMPUTER_DEMAND
        .lock()
        .ok()
        .is_some_and(|g| g.is_some_and(|at| at.elapsed() < Duration::from_secs(35)))
}
static WEATHER_DEMAND: Mutex<Option<(Route, Instant)>> = Mutex::new(None);
pub(crate) fn weather_requested(route: Route) {
    if let Ok(mut demand) = WEATHER_DEMAND.lock() { *demand = Some((route, Instant::now())); }
}
fn weather_active(route: &Route) -> bool {
    WEATHER_DEMAND.lock().ok().is_some_and(|demand| demand.as_ref()
        .is_some_and(|(owner, at)| owner == route && at.elapsed() < Duration::from_secs(8)))
}
pub fn computer_status() -> DataSnapshot {
    note_computer_demand();
    match cache().lock().ok().and_then(|s| s.clone()) {
        Some((at, mut data)) => {
            if at.elapsed() > Duration::from_millis(COMPUTER_STATUS_TTL_MS.into()) {
                data.status = "error".into();
                data.message = "电脑状态已过期，等待恢复采样".into();
            }
            data
        }
        None => snapshot(vec![], "empty", "正在采样电脑状态"),
    }
}
#[tauri::command]
pub fn local_widget_snapshot(source: String) -> Result<DataSnapshot, String> {
    match source.as_str() {
        "computer.status" => Ok(computer_status()),
        "agent.usage" => Ok(agent_usage()),
        "stocks.watchlist" => crate::stock_quotes::preview_snapshot(),
        "location.current" => Ok(crate::shared_location::snapshot()),
        "todos.upcoming" => Ok(crate::todos::snapshot()),
        "superagent.tickets" => Ok(crate::superagent_data::refresh()),
        other if crate::auth_provider::is_source(other) => crate::auth_provider::snapshot(other),
        _ => Err("不支持的数据源".into()),
    }
}
fn snapshot(rows: Vec<DataRow>, status: &str, message: &str) -> DataSnapshot {
    DataSnapshot {
        schema: 1,
        date: chrono::Local::now().format("%Y-%m-%d").to_string(),
        source: "computer.status".into(),
        ttl_ms: COMPUTER_STATUS_TTL_MS,
        status: status.into(),
        message: message.into(),
        rows,
    }
}
pub(crate) fn agent_usage() -> DataSnapshot {
    let mut data = snapshot(Vec::new(), "empty", "暂无 Agent 用量");
    data.source = "agent.usage".into();
    data.ttl_ms = 10_000;
    let Some((total, recent)) = agent_usage_counts() else { return data };
    data.rows = vec![
        row("today", "今日用量", total.to_string(), String::new(), ""),
        row("last60s", "近60秒", recent.to_string(), String::new(), ""),
    ];
    data.status = "ok".into();
    data.message.clear();
    data
}

pub(crate) fn agent_usage_counts() -> Option<(u64, u64)> {
    use std::io::Read;
    let path = std::env::temp_dir().join("pet-manager-bridge-state/component-usage/snapshot.json");
    let Ok(file) = std::fs::File::open(path) else { return None };
    let Ok(record) = serde_json::from_reader::<_, serde_json::Value>(file.take(4096)) else { return None };
    let date = chrono::Local::now().format("%Y-%m-%d").to_string();
    if record["day"].as_str() != Some(&date) { return None; }
    let Some(total) = record["today"].as_u64() else { return None };
    let now = chrono::Local::now().timestamp();
    let recent = record["windows"].as_object().into_iter().flatten()
        .filter(|(ts, _)| ts.parse::<i64>().is_ok_and(|s| s > now - 60 && s <= now))
        .filter_map(|(_, v)| v.as_u64()).fold(0u64, u64::saturating_add);
    Some((total, recent))
}

fn rate(bytes: u64, seconds: f64) -> String {
    if seconds <= 0.0 || !seconds.is_finite() {
        return "—".into();
    }
    let kib = bytes as f64 / seconds / 1024.0;
    if kib >= 1024.0 {
        format!("{:.1} MiB/s", kib / 1024.0)
    } else {
        format!("{kib:.1} KiB/s")
    }
}
fn row(id: &str, label: &str, value: String, detail: String, meta: &str) -> DataRow {
    DataRow {
        id: id.into(),
        label: label.into(),
        value: crate::widget_data::bounded_text(&value, 24),
        detail: crate::widget_data::bounded_text(&detail, 24),
        meta: meta.into(),
        tone: 0,
    }
}
// Query the volume containing the actual application data, including redirected profiles.
#[cfg(unix)]
fn disk_capacity(path: &Path) -> Option<(u64, u64)> {
    use std::os::unix::ffi::OsStrExt;
    let path = std::ffi::CString::new(path.as_os_str().as_bytes()).ok()?;
    let mut stat = std::mem::MaybeUninit::uninit();
    if unsafe { libc::statvfs(path.as_ptr(), stat.as_mut_ptr()) } != 0 { return None; }
    let stat = unsafe { stat.assume_init() };
    let unit = stat.f_frsize as u64;
    Some(((stat.f_bavail as u64).checked_mul(unit)?, (stat.f_blocks as u64).checked_mul(unit)?))
}

#[cfg(windows)]
fn disk_capacity(path: &Path) -> Option<(u64, u64)> {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::Storage::FileSystem::GetDiskFreeSpaceExW;
    let wide: Vec<_> = path.as_os_str().encode_wide().chain(Some(0)).collect();
    let (mut free, mut total) = (0, 0);
    let ok = unsafe { GetDiskFreeSpaceExW(wide.as_ptr(), &mut free, &mut total, std::ptr::null_mut()) };
    (ok != 0).then_some((free, total))
}

#[cfg(unix)]
fn separate_system_volume(data: &Path) -> Option<PathBuf> {
    use std::os::unix::fs::MetadataExt;
    // The writable macOS startup volume is paired with a sealed, read-only root.
    let data_root = Path::new("/System/Volumes/Data");
    let root = if cfg!(target_os = "macos") && data_root.is_dir() { data_root } else { Path::new("/") };
    (std::fs::metadata(root).ok()?.dev() != std::fs::metadata(data).ok()?.dev())
        .then(|| root.to_owned())
}

#[cfg(windows)]
fn separate_system_volume(data: &Path) -> Option<PathBuf> {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::Storage::FileSystem::{GetVolumeNameForVolumeMountPointW, GetVolumePathNameW};
    fn volume(path: &Path) -> Option<Vec<u16>> {
        let wide: Vec<_> = path.as_os_str().encode_wide().chain(Some(0)).collect();
        let mut mount = vec![0u16; 32768];
        let mut guid = [0u16; 64];
        if unsafe { GetVolumePathNameW(wide.as_ptr(), mount.as_mut_ptr(), mount.len() as u32) } == 0
            || unsafe { GetVolumeNameForVolumeMountPointW(mount.as_ptr(), guid.as_mut_ptr(), guid.len() as u32) } == 0 {
            return None;
        }
        Some(guid.to_vec())
    }
    let root = PathBuf::from(std::env::var_os("SystemRoot")?);
    (volume(&root)? != volume(data)?).then_some(root)
}

struct Sampler {
    data_dir: PathBuf,
    disk: Option<(Instant, Vec<DataRow>)>,
    system: sysinfo::System,
    networks: sysinfo::Networks,
    sampled: Instant,
    peak_cpu: f32,
}
impl Sampler {
    fn new(data_dir: PathBuf) -> Self {
        let mut system = sysinfo::System::new();
        system.refresh_cpu_usage();
        Self {
            data_dir,
            disk: None,
            system,
            networks: sysinfo::Networks::new_with_refreshed_list(),
            sampled: Instant::now(),
            peak_cpu: 0.0,
        }
    }
    fn sample(&mut self, peer: Option<std::net::SocketAddr>) -> DataSnapshot {
        let elapsed = self.sampled.elapsed().as_secs_f64();
        self.sampled = Instant::now();
        self.system.refresh_cpu_usage();
        self.system.refresh_memory();
        self.networks.refresh(true);
        let down = self
            .networks
            .values()
            .fold(0u64, |n, i| n.saturating_add(i.received()));
        let up = self
            .networks
            .values()
            .fold(0u64, |n, i| n.saturating_add(i.transmitted()));
        let total = self.system.total_memory();
        let used = self.system.used_memory();
        let memory = if total > 0 {
            format!("{:.0}%", used as f64 / total as f64 * 100.0)
        } else {
            "—".into()
        };
        let cpu = self.system.global_cpu_usage();
        self.peak_cpu = self.peak_cpu.max(cpu);
        let uptime = sysinfo::System::uptime();
        let gib = |bytes: u64| format!("{:.1} GiB", bytes as f64 / 1073741824.0);
        if self.disk.as_ref().is_none_or(|(at, _)| at.elapsed() >= Duration::from_secs(30)) {
            let (free, total) = disk_capacity(&self.data_dir)
                .map(|(f, t)| (gib(f), gib(t))).unwrap_or_else(|| ("—".into(), String::new()));
            let mut rows = vec![row("disk", "磁盘可用", free, total, "客户端数据所在卷：可用 / 总量")];
            if let Some((free, total)) = separate_system_volume(&self.data_dir).and_then(|root| disk_capacity(&root)) {
                rows.push(row("system_disk", "系统盘可用", gib(free), gib(total), "系统所在卷：可用 / 总量"));
            }
            self.disk = Some((Instant::now(), rows));
        }
        let ip = match peer {
            Some(address) => crate::local_ipv4_for_route(address),
            None => crate::detect_local_outgoing_ip(None),
        };
        let mut rows = vec![
            row(
                "cpu",
                "CPU",
                format!("{cpu:.0}%"),
                String::new(),
                "处理器总占用",
            ),
            row(
                "memory",
                "内存",
                memory,
                format!(
                    "{:.1}/{:.1} GiB",
                    used as f64 / 1073741824.0,
                    total as f64 / 1073741824.0
                ),
                "已用 / 总量",
            ),
            row(
                "down",
                "网络接收",
                rate(down, elapsed),
                String::new(),
                "全部网络接口合计",
            ),
            row(
                "up",
                "网络发送",
                rate(up, elapsed),
                String::new(),
                "含虚拟接口，非测速",
            ),
            row(
                "uptime",
                "开机时长",
                format!(
                    "{}h {}m",
                    uptime / 3600,
                    uptime % 3600 / 60
                ),
                String::new(),
                "电脑启动至今",
            ),
            row("available", "可用内存",
                if total > 0 { gib(self.system.available_memory()) } else { "—".into() },
                String::new(), "系统可供分配的内存"),
            row("swap", "交换空间", gib(self.system.used_swap()),
                gib(self.system.total_swap()), "已用 / 总量"),
            row("peak_cpu", "CPU 峰值", format!("{:.0}%", self.peak_cpu),
                String::new(), "客户端本次运行的采样峰值"),
        ];
        if let Some((_, disks)) = &self.disk { rows.extend(disks.iter().cloned()); }
        rows.push(row("ip", "本机 IPv4", ip.unwrap_or_else(|| "—".into()), String::new(),
            if peer.is_some() { "到当前无线设备的本机地址" } else { "默认网络出口地址" }));
        snapshot(rows, "ok", "")
    }
}
fn todo_due(last: Option<&(Route, Instant, serde_json::Value)>, route: &Route,
           now: Instant, payload: &serde_json::Value, ttl_ms: u64) -> bool {
    last.is_none_or(|(old_route, sent, old)| {
        old_route != route || old != payload || now.duration_since(*sent) >= Duration::from_millis(ttl_ms / 2)
    })
}

pub fn start(usb: crate::usb_serial::UsbSerialManager, data_dir: PathBuf) {
    crate::superagent_data::start();
    let providers_usb = usb.clone();
    // Provider HTTP deadlines must not stall the local sampler or expiry updates.
    std::thread::Builder::new()
        .name("widget-providers".into())
        .spawn(move || loop {
            std::thread::sleep(Duration::from_secs(2));
            let Some(target) = Target::current(&providers_usb) else {
                continue;
            };
            for source in crate::auth_provider::push_sources() {
                if let Ok(snapshot) = crate::auth_provider::snapshot(source) {
                    if let Ok(payload) = serde_json::to_value(snapshot) {
                        let _ = target.publish(&providers_usb, &payload);
                    }
                }
            }
        })
        .expect("start widget providers");
    // Sampling runs away from async audio/network workers and never enumerates processes.
    std::thread::Builder::new()
        .name("local-widget-sampler".into())
        .spawn(move || {
            let mut sampler = Sampler::new(data_dir);
            let mut todo_sent = None;
            let mut usage_sent = None;
            let mut tickets_sent = None;
            let mut location_sent: Option<(Route, Instant, String)> = None;
            let mut last_sampled: Option<Instant> = None;
            loop {
                std::thread::sleep(Duration::from_secs(2));
                let target = Target::current(&usb);
                if target.is_none()
                    && !computer_demand_active()
                    && last_sampled.is_some_and(|at| at.elapsed() < Duration::from_secs(24))
                {
                    location_sent = None;
                    todo_sent = None;
                    usage_sent = None;
                    tickets_sent = None;
                    continue;
                }
                let sample = sampler.sample(target.as_ref().and_then(Target::wifi_address));
                last_sampled = Some(Instant::now());
                if let Ok(mut data) = cache().lock() {
                    *data = Some((Instant::now(), sample.clone()));
                }
                let Some(target) = target else {
                    location_sent = None;
                    todo_sent = None;
                    usage_sent = None;
                    tickets_sent = None;
                    continue;
                };
                if let Ok(mut payload) = serde_json::to_value(sample) {
                    payload["weatherProbe"] = true.into();
                    if weather_active(&target.route) {
                        payload["sceneWeather"] = crate::app_weather::scene_sample(chrono::Utc::now().timestamp()).into();
                    }
                    let _ = target.publish(&usb, &payload);
                }
                let usage = agent_usage();
                if usage.status == "ok" || usage_sent.is_some() {
                    if let Ok(mut payload) = serde_json::to_value(&usage) {
                        payload["clearOnExpire"] = true.into();
                        if todo_due(usage_sent.as_ref(), &target.route, Instant::now(), &payload, usage.ttl_ms.into())
                            && target.publish(&usb, &payload).is_ok() {
                            usage_sent = (usage.status == "ok").then(|| (target.route.clone(), Instant::now(), payload));
                        }
                    }
                }
                let todos = crate::todos::snapshot();
                let ttl_ms = u64::from(todos.ttl_ms);
                if let Ok(payload) = serde_json::to_value(todos) {
                    if todo_due(todo_sent.as_ref(), &target.route, Instant::now(), &payload, ttl_ms) {
                        todo_sent = target.publish(&usb, &payload).ok()
                            .map(|()| (target.route.clone(), Instant::now(), payload));
                    }
                }
                let tickets = crate::superagent_data::snapshot();
                if tickets.status != "error" {
                    let ttl_ms = u64::from(tickets.ttl_ms);
                    if let Ok(payload) = serde_json::to_value(&tickets) {
                        if todo_due(tickets_sent.as_ref(), &target.route, Instant::now(), &payload, ttl_ms)
                            && target.publish(&usb, &payload).is_ok()
                        {
                            tickets_sent = Some((target.route.clone(), Instant::now(), payload));
                        }
                    }
                }
                if target.supports_expiry() {
                    let location = crate::shared_location::snapshot();
                    if let Ok(serialized) = serde_json::to_string(&location) {
                        let due = location_sent.as_ref().is_none_or(|(route, at, previous)| {
                            *route != target.route
                                || *previous != serialized
                                || at.elapsed() >= Duration::from_secs(20)
                        });
                        if !due {
                            continue;
                        }
                        if let Ok(mut payload) = serde_json::to_value(&location) {
                            payload["clearOnExpire"] = true.into();
                            if target.publish(&usb, &payload).is_ok() {
                                location_sent = Some((target.route, Instant::now(), serialized));
                            }
                        }
                    }
                }
            }
        })
        .expect("start local widget sampler");
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn unchanged_todos_renew_before_expiry_and_new_route_sends_immediately() {
        let route = Route::Usb {board:"test".into(), connection:1};
        let next = Route::Usb {board:"test".into(), connection:2};
        let now = Instant::now();
        let data = serde_json::json!({"status":"ok","rows":[]});
        let last = Some((route.clone(), now, data.clone()));
        assert!(todo_due(None, &route, now, &data, 30_000));
        assert!(!todo_due(last.as_ref(), &route, now + Duration::from_secs(14), &data, 30_000));
        assert!(todo_due(last.as_ref(), &route, now + Duration::from_secs(15), &data, 30_000));
        assert!(todo_due(last.as_ref(), &next, now, &data, 30_000));
        assert!(todo_due(last.as_ref(), &route, now, &serde_json::Value::Null, 30_000));

        let mut sent = None;
        let mut deliveries = 0;
        for tick in 0..=150 {
            let at = now + Duration::from_secs(tick * 2);
            if todo_due(sent.as_ref(), &route, at, &data, 30_000) {
                if let Some((_, previous, _)) = sent.as_ref() {
                    assert!(at.duration_since(*previous) < Duration::from_secs(30));
                }
                deliveries += 1;
                sent = Some((route.clone(), at, data.clone()));
            }
        }
        assert_eq!(deliveries, 19);
    }
    #[test]
    fn rate_uses_measured_interval() {
        assert_eq!(rate(2048, 2.0), "1.0 KiB/s");
        assert_eq!(rate(2097152, 2.0), "1.0 MiB/s");
        assert_eq!(rate(1, 0.0), "—");
    }
    #[test]
    fn local_sample_is_bounded_and_contains_no_identity() {
        let dir = tempfile::tempdir().unwrap();
        assert!(disk_capacity(dir.path()).is_some_and(|(free, total)| total > 0 && free <= total));
        assert!(disk_capacity(&dir.path().join("missing")).is_none());
        let mut sampler = Sampler::new(dir.path().to_owned());
        let first = sampler.sample(None);
        let result = sampler.sample(None);
        let ids: Vec<_> = result.rows.iter().map(|r| r.id.as_str()).collect();
        assert_eq!(ids.contains(&"system_disk"), separate_system_volume(dir.path()).and_then(|p| disk_capacity(&p)).is_some());
        let ids: Vec<_> = ids.into_iter().filter(|id| *id != "system_disk").collect();
        assert_eq!(ids, ["cpu", "memory", "down", "up", "uptime", "available", "swap", "peak_cpu", "disk", "ip"]);
        let percent = |r: &DataRow| r.value.trim_end_matches('%').parse::<u32>().unwrap();
        assert_eq!(percent(&result.rows[7]), percent(&first.rows[0]).max(percent(&result.rows[0])));
        assert_eq!(result.rows[6].value, format!("{:.1} GiB", sampler.system.used_swap() as f64 / 1073741824.0));
        if sampler.system.total_memory() > 0 {
            assert_eq!(result.rows[5].value, format!("{:.1} GiB", sampler.system.available_memory() as f64 / 1073741824.0));
        }
        for r in result.rows {
            assert!(
                r.id.len() <= 23
                    && r.label.len() <= 36
                    && r.value.len() <= 24
                    && r.detail.len() <= 24
                    && r.meta.len() <= 63
            );
        }
    }
}
