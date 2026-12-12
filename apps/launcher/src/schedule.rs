//! 非公開ソースのスケジュール実行。
//!
//! ランチャーが前面にいる間だけ動く。`<private_base>manifest.json` を時々取り直し、
//! `schedule`（"HH:MM"、現地時刻）を持つアプリのうち「今日まだ実行しておらず、時刻を
//! 過ぎた」ものを 1 つ起動する。最終実行日はランチャーの storage に残すので、
//! 時刻にランチャーがいなかった（別のアプリを使っていた・電源が切れていた）ぶんは
//! ランチャーに戻ったときに起動する。
//!
//! 未設定・取得失敗・時刻未同期のときは何もしない（画面に何も出さない）。

use wasmos_sdk::http::Fetch;
use wasmos_sdk::{log, storage, system, AppInfo};

/// 非公開ソースの base URL（末尾は `/`）。書き込みページから USB シリアルの `private` コマンドで書く
const KEY_BASE: &str = "private_base";
/// UTC からの時差（分）
const KEY_OFFSET: &str = "utc_offset";
/// 最終実行日（"<id> <日>" を 1 行ずつ。日は現地時刻での UNIX 日数）
const KEY_LAST: &str = "last_runs";

/// 時差の既定（日本時間）
const DEFAULT_OFFSET_MIN: i32 = 9 * 60;
/// 実行すべきものが無いかを見る間隔
pub const CHECK_MS: u32 = 30_000;
/// manifest を取り直す間隔
const REFRESH_MS: u64 = 5 * 60_000;

fn load_str(key: &str) -> String {
    storage::get(key)
        .and_then(|v| String::from_utf8(v).ok())
        .unwrap_or_default()
}

fn base_url() -> String {
    load_str(KEY_BASE)
}

fn utc_offset_min() -> i32 {
    load_str(KEY_OFFSET).parse().unwrap_or(DEFAULT_OFFSET_MIN)
}

/// "HH:MM" → 0 時からの分
fn parse_hhmm(s: &str) -> Option<u32> {
    let (h, m) = s.split_once(':')?;
    let (h, m): (u32, u32) = (h.parse().ok()?, m.parse().ok()?);
    (h < 24 && m < 60).then_some(h * 60 + m)
}

/// manifest.json から (id, 0 時からの分) を拾う。schedule の無い・読めないアプリは飛ばす
fn parse_manifest(body: &[u8]) -> Option<Vec<(String, u32)>> {
    let v: serde_json::Value = serde_json::from_slice(body).ok()?;
    Some(
        v["apps"]
            .as_array()?
            .iter()
            .filter_map(|a| {
                let id = a["id"].as_str()?;
                let at = parse_hhmm(a["schedule"].as_str()?)?;
                Some((id.to_string(), at))
            })
            .collect(),
    )
}

fn load_last_runs() -> Vec<(String, i64)> {
    load_str(KEY_LAST)
        .lines()
        .filter_map(|l| {
            let (id, day) = l.split_once(' ')?;
            Some((id.to_string(), day.parse().ok()?))
        })
        .collect()
}

pub struct Scheduler {
    pub timer: u32,
    fetch: Option<Fetch>,
    /// 最後に取れた manifest の (id, 分)
    entries: Vec<(String, u32)>,
    /// 最後に取りに行った時刻（now-ms）
    fetched_at: Option<u64>,
}

impl Scheduler {
    /// 最初の確認は `first_ms` 後（ランチャーに戻ったときの取りこぼしの回収）
    pub fn new(first_ms: u32) -> Self {
        Self {
            timer: system::set_timer(first_ms),
            fetch: None,
            entries: Vec::new(),
            fetched_at: None,
        }
    }

    /// タイマーごとに呼ぶ。起動したら true（このコールバックが返るとランチャーは終わる）
    pub fn check(&mut self, apps: &[AppInfo]) -> bool {
        let base = base_url();
        if base.is_empty() {
            return false;
        }
        let now = system::now_ms();
        let stale = self
            .fetched_at
            .is_none_or(|t| now.saturating_sub(t) >= REFRESH_MS);
        if self.fetch.is_none() && stale {
            self.fetched_at = Some(now);
            match Fetch::get(&format!("{base}manifest.json")) {
                Ok(f) => self.fetch = Some(f),
                Err(e) => {
                    log(format!("schedule: {e}"));
                    self.entries.clear();
                }
            }
        }
        self.run_due(apps)
    }

    /// `Event::Io` ごとに呼ぶ。起動したら true
    pub fn on_io(&mut self, apps: &[AppInfo]) -> bool {
        let Some(result) = self.fetch.as_mut().and_then(|f| f.poll()) else {
            return false;
        };
        self.fetch = None;
        self.entries = match result {
            Ok(r) if r.status == 200 => parse_manifest(&r.body).unwrap_or_else(|| {
                log("schedule: manifest.json を読めない");
                Vec::new()
            }),
            Ok(r) => {
                log(format!("schedule: HTTP {}", r.status));
                Vec::new()
            }
            Err(e) => {
                log(format!("schedule: {e}"));
                Vec::new()
            }
        };
        self.run_due(apps)
    }

    fn run_due(&mut self, apps: &[AppInfo]) -> bool {
        if self.entries.is_empty() {
            return false;
        }
        let Some(wall) = system::wall_ms() else {
            return false;
        };
        let local = (wall / 1000) as i64 + utc_offset_min() as i64 * 60;
        let today = local.div_euclid(86_400);
        let minute = (local.rem_euclid(86_400) / 60) as u32;

        let mut last = load_last_runs();
        let ran_today =
            |last: &[(String, i64)], id: &str| last.iter().any(|(i, d)| i == id && *d >= today);
        let Some((id, _)) = self.entries.iter().find(|(id, at)| {
            *at <= minute
                && !ran_today(&last, id)
                // 入っていないアプリは黙って飛ばす（入れるのは本体の仕事）
                && apps.iter().any(|a| &a.id == id)
        }) else {
            return false;
        };

        // 先に記録する（起動先が落ちても、同じ日にもう一度は起動しない）
        last.retain(|(i, _)| i != id && self.entries.iter().any(|(e, _)| e == i));
        last.push((id.clone(), today));
        let text: String = last.iter().map(|(i, d)| format!("{i} {d}\n")).collect();
        if let Err(e) = storage::set(KEY_LAST, text.as_bytes()) {
            // 記録できないと何度も起動してしまうので起動しない
            log(format!("schedule: {e}"));
            return false;
        }
        log(format!("schedule: launch {id}"));
        system::launch(id, "");
        true
    }
}
