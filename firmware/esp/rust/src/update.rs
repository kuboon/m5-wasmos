//! アプリの更新。GitHub Pages の manifest.json を読み、変わった .cwasm だけ取ってくる。
//!
//! wasm ではなくホスト側で実装しているので、ランチャーが壊れていても更新できる。
//!
//! 非公開ソース（ランチャーの storage の `private_base`。USB シリアルの `private` コマンドで
//! 書く）があれば、`<base>manifest.json` のアプリも入れる。
//!
//! - 保存: 公開側は従来どおり取ってきた manifest.json をそのまま、非公開側は公開側と id が
//!   重なるものを除いて manifest-private.json に書く。.cwasm はどちらも `<id>.cwasm`
//! - id が重なったら公開側を使う（ランチャーなど本体と一緒に配っているアプリを LAN の
//!   サーバが置き換えないように。`.cwasm` のファイル名も id なので両方は置けない）
//! - 非公開ソースに届かない・読めない（engine 違いを含む）ときは、ログに残して公開側の更新だけで
//!   終える。前に入れた非公開アプリはそのまま残す（外出先で消えないように）
//! - `private_base` が無ければ非公開側は取りに行かず、入っているアプリにも数えない

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use wasmos_host::{AppMeta, Runtime};

use crate::hw;
use crate::platform::{self, EspPlatform};
use crate::screen;

/// 更新元。main ブランチの GitHub Pages
pub const MANIFEST_URL: &str = "https://kuboon.github.io/m5-wasmos/apps/manifest.json";
const LOCAL_MANIFEST: &str = "manifest.json";
/// 非公開ソースから入れたアプリの一覧（公開側と id が重なるものは除いてある）
const LOCAL_PRIVATE_MANIFEST: &str = "manifest-private.json";
/// 非公開ソースの base URL を置く、ランチャーの storage のキー（apps/launcher/src/schedule.rs と同じ）
const PRIVATE_BASE_KEY: &str = "private_base";

#[derive(Serialize, Deserialize)]
pub struct Manifest {
    pub engine: String,
    pub apps: Vec<App>,
}

#[derive(Serialize, Deserialize)]
pub struct App {
    pub id: String,
    pub name: String,
    pub version: String,
    #[serde(default)]
    pub description: String,
    pub color: String,
    #[serde(default)]
    pub hidden: bool,
    pub cwasm: String,
    #[serde(rename = "cwasmSha256")]
    pub cwasm_sha256: String,
    /// 毎日この時刻（"HH:MM"）にランチャーが起動する。読むのはランチャーで、本体は使わない
    #[serde(default, skip_serializing_if = "Option::is_none")]
    #[allow(dead_code)]
    pub schedule: Option<String>,
}

impl App {
    pub fn meta(&self) -> AppMeta {
        let rgb = u32::from_str_radix(self.color.trim_start_matches('#'), 16).unwrap_or(0x64748b);
        AppMeta {
            id: self.id.clone(),
            name: self.name.clone(),
            version: self.version.clone(),
            description: self.description.clone(),
            color: 0xff00_0000 | rgb,
            hidden: self.hidden,
        }
    }
}

fn local_manifest(name: &str) -> Option<Manifest> {
    serde_json::from_slice(&hw::file_read(name)?).ok()
}

/// 非公開ソースの base URL（末尾は `/`。ランチャーと同じく `<base>manifest.json` を読む）。未設定なら None
fn private_base() -> Option<String> {
    let name = platform::storage_file(crate::LAUNCHER, PRIVATE_BASE_KEY)?;
    let raw = hw::file_read(&name)?;
    let base = core::str::from_utf8(&raw).ok()?.trim();
    (!base.is_empty()).then(|| base.to_string())
}

/// 入っているアプリ。公開側のあとに非公開側（private_base があるときだけ）。id が重なったら公開側
pub fn installed() -> Vec<App> {
    let mut apps = local_manifest(LOCAL_MANIFEST)
        .map(|m| m.apps)
        .unwrap_or_default();
    if private_base().is_some() {
        for app in local_manifest(LOCAL_PRIVATE_MANIFEST)
            .map(|m| m.apps)
            .unwrap_or_default()
        {
            if !apps.iter().any(|a| a.id == app.id) {
                apps.push(app);
            }
        }
    }
    apps
}

/// ブロックして 1 つ取ってくる（更新中は他に何も動かさない）
fn fetch(url: &str) -> Result<Vec<u8>, String> {
    let h = hw::http_start("GET", url, "", &[]);
    let deadline = hw::now_ms() + 60_000;
    loop {
        match hw::http_poll(h) {
            hw::HttpPoll::Pending if hw::now_ms() < deadline => hw::delay_ms(20),
            hw::HttpPoll::Pending => {
                hw::http_free(h);
                return Err(format!("timeout: {url}"));
            }
            hw::HttpPoll::Done { status, body } => {
                hw::http_free(h);
                return if status == 200 {
                    Ok(body)
                } else {
                    Err(format!("HTTP {status}: {url}"))
                };
            }
            hw::HttpPoll::Failed(e) => {
                hw::http_free(h);
                return Err(format!("{e}: {url}"));
            }
        }
    }
}

fn hex(bytes: &[u8]) -> String {
    let mut s = String::with_capacity(bytes.len() * 2);
    for b in bytes {
        s.push_str(&format!("{b:02x}"));
    }
    s
}

/// manifest（の URL）からの相対 URL を解決する
fn resolve(manifest_url: &str, rel: &str) -> String {
    if rel.contains("://") {
        return rel.to_string();
    }
    let base = &manifest_url[..manifest_url.rfind('/').map(|i| i + 1).unwrap_or(0)];
    format!("{base}{rel}")
}

fn parse_manifest(raw: &[u8], what: &str) -> Result<Manifest, String> {
    let m: Manifest = serde_json::from_slice(raw).map_err(|e| format!("{what}: {e}"))?;
    if m.engine != wasmos_host::engine::ENGINE_ID {
        return Err(format!(
            "ファームウェアの更新が必要です（{what}: {} / 本体: {}）",
            m.engine,
            wasmos_host::engine::ENGINE_ID
        ));
    }
    Ok(m)
}

/// `apps` のうち、`local` と sha256 が違う・ファイルが無いものを取ってくる。戻り値は取得した数
fn fetch_apps(
    rt: &mut Runtime<EspPlatform>,
    apps: &[App],
    local: Option<&Manifest>,
    manifest_url: &str,
    title: &str,
) -> Result<usize, String> {
    let have = |app: &App| {
        local
            .and_then(|m| m.apps.iter().find(|a| a.id == app.id))
            .is_some_and(|a| a.cwasm_sha256 == app.cwasm_sha256)
            && hw::file_read(&format!("{}.cwasm", app.id)).is_some()
    };

    let mut fetched = 0;
    let total = apps.len();
    for (i, app) in apps.iter().enumerate() {
        if have(app) {
            continue;
        }
        screen::message(rt, title, &format!("{} ({}/{total})", app.name, i + 1));
        let bin = fetch(&resolve(manifest_url, &app.cwasm))?;
        let digest = hex(&Sha256::digest(&bin));
        if digest != app.cwasm_sha256 {
            return Err(format!("{}: sha256 が一致しません", app.id));
        }
        if !hw::file_write(&format!("{}.cwasm", app.id), &bin) {
            return Err(format!("{}: 保存に失敗しました", app.id));
        }
        fetched += 1;
    }
    Ok(fetched)
}

pub struct Outcome {
    /// 取得したアプリの数（公開側と非公開側の合計）
    pub fetched: usize,
    /// 非公開ソースを更新できなかった理由（公開側の更新は済んでいる）
    pub private_error: Option<String>,
}

pub fn run(rt: &mut Runtime<EspPlatform>) -> Result<Outcome, String> {
    screen::message(rt, "更新を確認しています", MANIFEST_URL);
    let raw = fetch(MANIFEST_URL)?;
    let remote = parse_manifest(&raw, "サイト")?;
    let local = local_manifest(LOCAL_MANIFEST);
    let mut fetched = fetch_apps(
        rt,
        &remote.apps,
        local.as_ref(),
        MANIFEST_URL,
        "アプリを取得しています",
    )?;
    if !hw::file_write(LOCAL_MANIFEST, &raw) {
        return Err("manifest の保存に失敗しました".into());
    }

    let mut private_error = None;
    if let Some(base) = private_base() {
        match run_private(rt, &base, &remote.apps) {
            Ok(n) => fetched += n,
            Err(e) => {
                hw::log(&format!("update: private source skipped: {e}"));
                // 前に入れた非公開アプリは残す。ただし今の公開側と重なるものは外す
                if let Some(mut old) = local_manifest(LOCAL_PRIVATE_MANIFEST) {
                    if drop_public_ids(&mut old.apps, &remote.apps) {
                        save_private(&old);
                    }
                }
                private_error = Some(e);
            }
        }
    }
    Ok(Outcome {
        fetched,
        private_error,
    })
}

/// 公開側と id が重なる非公開アプリを外す（公開側を使う）。外したら true
fn drop_public_ids(apps: &mut Vec<App>, public: &[App]) -> bool {
    let before = apps.len();
    apps.retain(|a| {
        let dup = public.iter().any(|p| p.id == a.id);
        if dup {
            hw::log(&format!(
                "update: private app {} is also public; using the public one",
                a.id
            ));
        }
        !dup
    });
    apps.len() != before
}

fn save_private(m: &Manifest) -> bool {
    match serde_json::to_vec(m) {
        Ok(bytes) => hw::file_write(LOCAL_PRIVATE_MANIFEST, &bytes),
        Err(_) => false,
    }
}

/// 非公開ソースを更新する。戻り値は取得したアプリの数
fn run_private(rt: &mut Runtime<EspPlatform>, base: &str, public: &[App]) -> Result<usize, String> {
    let url = format!("{base}manifest.json");
    screen::message(rt, "非公開アプリを確認しています", &url);
    let mut remote = parse_manifest(&fetch(&url)?, "非公開ソース")?;
    drop_public_ids(&mut remote.apps, public);
    let local = local_manifest(LOCAL_PRIVATE_MANIFEST);
    let fetched = fetch_apps(
        rt,
        &remote.apps,
        local.as_ref(),
        &url,
        "非公開アプリを取得しています",
    )?;
    if !save_private(&remote) {
        return Err("manifest-private.json の保存に失敗しました".into());
    }
    hw::log(&format!(
        "update: private source: {} apps, fetched {fetched}",
        remote.apps.len()
    ));
    Ok(fetched)
}
