use crate::Notes;

/// A release that can replace the running app.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Update {
    /// The name shown to people, such as `1.4.0`.
    pub version: String,
    /// What changed. Show all of it with [`State::Available`]. `None` only for a
    /// release published before notes were required. Offer that one as well.
    pub notes: Option<Notes>,
    /// Size of the download in bytes. That is less than the app if there is a
    /// patch for the installed version. If the patch fails, the release is
    /// reported again with the size of the whole package.
    pub size: u64,
}

/// What the app should show.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub enum State {
    /// Nothing: no release is known, and nobody asked for a check.
    #[default]
    Idle,
    /// Offer the update.
    Available(Update),
    /// Android has to allow installs from this app first. `install` opens the
    /// settings screen, and the update continues when the user comes back.
    Permission(Update),
    /// Receiving the package.
    Downloading {
        /// The release being downloaded.
        update: Update,
        /// Bytes received so far.
        done: u64,
    },
    /// Android is replacing the app, which closes it. This cannot be cancelled.
    Installing(Update),
    /// Android is asking the user to confirm.
    Confirming(Update),
    /// The update stopped, with a reason and optional specific detail from the
    /// engine or Android. `install` tries again.
    Failed {
        /// The release that failed to install.
        update: Update,
        /// Coarse category of the failure.
        reason: Reason,
        /// Specific cause when known (for example `"No key for the update"`),
        /// or empty if Android gave no extra detail. Show this instead of
        /// guessing a cause such as "no Wi-Fi".
        detail: String,
    },
    /// Looking for a release because the app called `check`.
    Checking,
    /// That check found nothing newer.
    Current,
    /// That check got no usable answer, with the actual cause (for example
    /// `"No release manifest found (HTTP 404)"`, `"Update check timed out"`, or
    /// `"Could not reach update server"`). Show this detail rather than
    /// assuming the device is offline.
    Unreachable(String),
}

/// Why an update stopped.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Reason {
    /// The download did not finish.
    Network,
    /// The device is out of space.
    Storage,
    /// The download differs from what the release promised.
    Damaged,
    /// The package is not a newer version of this app from the same signer.
    Rejected,
    /// Device policy or a security scanner refused it.
    Blocked,
    /// The device cannot run it, or the app lacks the key to open it.
    Incompatible,
    /// Android refused without giving one of the causes above.
    System,
}

impl Reason {
    /// Accurate fallback message when [`State::Failed`] carries no finer
    /// `detail`. Never claims Wi-Fi is disconnected when the cause is unknown.
    pub fn message(self) -> &'static str {
        match self {
            Self::Network => "The download did not finish.",
            Self::Storage => "There is not enough free space on this device.",
            Self::Damaged => "The download arrived damaged.",
            Self::Rejected => "The download is not a newer version of this app.",
            Self::Blocked => "This device does not allow the update.",
            Self::Incompatible => "This copy of the app cannot install the update.",
            Self::System => "Android refused the update.",
        }
    }
}

impl State {
    /// The release this state concerns.
    pub fn update(&self) -> Option<&Update> {
        match self {
            Self::Idle | Self::Checking | Self::Current | Self::Unreachable(_) => None,
            Self::Available(update)
            | Self::Permission(update)
            | Self::Downloading { update, .. }
            | Self::Installing(update)
            | Self::Confirming(update)
            | Self::Failed { update, .. } => Some(update),
        }
    }

    /// Specific failure detail reported by the engine or Android, if any.
    pub fn detail(&self) -> Option<&str> {
        match self {
            Self::Failed { detail, .. } | Self::Unreachable(detail) if !detail.is_empty() => {
                Some(detail)
            }
            _ => None,
        }
    }

    /// User-facing explanation for [`State::Failed`] or [`State::Unreachable`].
    /// Prefers the exact `detail` reported by the engine (such as HTTP status,
    /// timeout, or missing key) and falls back to an accurate generic message
    /// without guessing that Wi-Fi is disconnected.
    pub fn failure_message(&self) -> Option<&str> {
        match self {
            Self::Failed { reason, detail, .. } => {
                if !detail.is_empty() {
                    Some(detail)
                } else {
                    Some(reason.message())
                }
            }
            Self::Unreachable(detail) => {
                if !detail.is_empty() {
                    Some(detail)
                } else {
                    Some("Could not reach the update server.")
                }
            }
            _ => None,
        }
    }

    /// Read the ordinals of `State.Kind` and `State.Reason` in the Java half.
    #[cfg_attr(not(target_os = "android"), allow(dead_code))]
    pub(crate) fn decode(
        kind: i32,
        reason: i32,
        done: i64,
        update: Update,
        detail: String,
    ) -> Self {
        match kind {
            1 => Self::Available(update),
            2 => Self::Permission(update),
            3 => Self::Downloading {
                update,
                done: done.try_into().unwrap_or_default(),
            },
            4 => Self::Installing(update),
            5 => Self::Confirming(update),
            6 => Self::Failed {
                update,
                reason: match reason {
                    1 => Reason::Network,
                    2 => Reason::Storage,
                    3 => Reason::Damaged,
                    4 => Reason::Rejected,
                    5 => Reason::Blocked,
                    6 => Reason::Incompatible,
                    _ => Reason::System,
                },
                detail,
            },
            7 => Self::Checking,
            8 => Self::Current,
            9 => Self::Unreachable(detail),
            _ => Self::Idle,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The constants of a Java enum, in order.
    fn constants(name: &str) -> Vec<String> {
        let source = include_str!("../android/java/io/github/alexgorbatchev/updater/State.java");
        let (_, body) = source.split_once(&format!("enum {name} {{")).unwrap();
        let (body, _) = body.split_once('}').unwrap();
        body.lines()
            .map(|line| line.trim().trim_end_matches(','))
            .filter(|line| !line.is_empty() && line.bytes().all(|b| b.is_ascii_uppercase()))
            .map(str::to_lowercase)
            .collect()
    }

    fn name(value: &impl std::fmt::Debug) -> String {
        let text = format!("{value:?}");
        let end = text.find(|c: char| !c.is_alphanumeric());
        text[..end.unwrap_or(text.len())].to_lowercase()
    }

    #[test]
    fn every_java_state_and_reason_has_its_rust_counterpart() {
        let update = Update {
            version: "1.4.0".into(),
            notes: Notes::parse("Faster"),
            size: 9,
        };
        let kinds = constants("Kind");
        assert_eq!(kinds.len(), 10);
        for (i, kind) in kinds.iter().enumerate() {
            let state = State::decode(i as i32, 1, 5, update.clone(), String::new());
            assert_eq!(&name(&state), kind);
            assert_eq!(state.update(), (1..=6).contains(&i).then_some(&update));
        }
        let reasons = constants("Reason");
        assert_eq!(reasons.len(), 8);
        for (i, reason) in reasons.iter().enumerate().skip(1) {
            let State::Failed { reason: found, .. } =
                State::decode(6, i as i32, 0, update.clone(), String::new())
            else {
                panic!("not a failure");
            };
            assert_eq!(&name(&found), reason);
            assert!(!found.message().is_empty());
        }
    }

    #[test]
    fn a_download_reports_its_progress() {
        let State::Downloading { done, .. } =
            State::decode(3, 0, 5, Update::default(), String::new())
        else {
            panic!("not a download");
        };
        assert_eq!(done, 5);
    }

    #[test]
    fn failure_and_unreachable_preserve_exact_detail_and_fall_back_honestly() {
        let unreachable = State::decode(
            9,
            0,
            0,
            Update::default(),
            "No release manifest found (HTTP 404)".into(),
        );
        assert_eq!(
            unreachable.detail(),
            Some("No release manifest found (HTTP 404)")
        );
        assert_eq!(
            unreachable.failure_message(),
            Some("No release manifest found (HTTP 404)")
        );

        let unreachable_empty = State::decode(9, 0, 0, Update::default(), String::new());
        assert_eq!(unreachable_empty.detail(), None);
        assert_eq!(
            unreachable_empty.failure_message(),
            Some("Could not reach the update server.")
        );

        let failed_detail = State::decode(
            6,
            6,
            0,
            Update::default(),
            "Wrong key for the update".into(),
        );
        assert_eq!(failed_detail.detail(), Some("Wrong key for the update"));
        assert_eq!(
            failed_detail.failure_message(),
            Some("Wrong key for the update")
        );

        let failed_fallback = State::decode(6, 1, 0, Update::default(), String::new());
        assert_eq!(failed_fallback.detail(), None);
        assert_eq!(
            failed_fallback.failure_message(),
            Some("The download did not finish.")
        );
        assert_eq!(State::Idle.failure_message(), None);
    }
}
