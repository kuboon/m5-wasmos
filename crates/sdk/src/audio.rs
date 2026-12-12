//! 音声の再生（MP3 のストリーム）。
//!
//! 再生はホストの持ち物なので、アプリが終わっても、別のアプリが前面に来ても止まらない。
//! 止めたいときは `stop` を呼ぶ。終わった・失敗したことは `Event::AudioEnded` で
//! そのとき前面にいるアプリに届く（頼んだアプリが前面にいなければ届かないこともある）。
//!
//! ```ignore
//! audio::set_volume(60);
//! audio::play("https://example.com/news.mp3")?;
//! // on_event:
//! if let Event::AudioEnded(r) = event { /* r: Result<(), String> */ }
//! ```

use crate::bindings::wasmos::os::audio as host;

/// url（http / https）の MP3 を取得しながら再生する。今の再生は置き換える
pub fn play(url: &str) -> Result<(), String> {
    host::play(url)
}

/// 再生を止める（鳴っていなければ何もしない。`AudioEnded` は来ない）
pub fn stop() {
    host::stop()
}

/// 音量 0..=100（超えた分は 100）
pub fn set_volume(percent: u8) {
    host::set_volume(percent.min(100))
}

/// 今の音量
pub fn volume() -> u8 {
    host::volume()
}

/// 再生中の url（止まっていれば None）
pub fn playing() -> Option<String> {
    host::playing()
}
