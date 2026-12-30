//! What a consumer makes of the venue that has just spoken to it.
//!
//! A consumer is anything that accepts what a venue says: a client, a
//! feed subscriber, a standby. These are rules 1 to 7 of "What a consumer
//! does" in `docs/wire_v5.md`, as one function, so that every consumer
//! gives the same answer. `include/planck/wire/following.hpp` is the same
//! function in C++, and both are tested against
//! `tests/fixtures/wire/following_cases.txt`.
//!
//! Keep one [`Following`] for each venue a program talks to. Hand
//! [`Following::take`] the [`VenueId`] and the epoch from every
//! `LoginAccepted`, every feed datagram and the head of every snapshot and
//! replay, and act on the [`Verdict`].

use crate::types::VenueId;

/// The answer to "is this the venue I follow?". The first three are yes.
/// The rest are no, and say why.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[repr(u8)]
pub enum Verdict {
    /// The start already followed. Carry on.
    Same = 0,
    /// Nothing was followed yet, and this is now it (rule 1).
    First = 1,
    /// A later generation of the history followed (rule 5). It is the new
    /// floor, and nothing held from the generation before carries over: a
    /// subscriber goes stale and takes a snapshot, a client reconciles.
    Newer = 2,
    /// Another history, or no history where one was expected (rule 2).
    WrongHistory = 3,
    /// A generation below the highest seen: the venue that was replaced
    /// (rule 3).
    Stale = 4,
    /// The generation followed, under another epoch: a second venue
    /// started from a copy of the first one's files (rule 4). Nothing on
    /// the wire says which of the two is the rightful one. Stay, and say
    /// so loudly.
    Twin = 5,
    /// An unmanaged venue, and this consumer was not told to allow one
    /// (rule 7).
    Unmanaged = 6,
}

impl Verdict {
    /// Every verdict, in the order of its number.
    pub const ALL: [Self; 7] = [
        Self::Same,
        Self::First,
        Self::Newer,
        Self::WrongHistory,
        Self::Stale,
        Self::Twin,
        Self::Unmanaged,
    ];

    /// Whether the venue is one to go on listening to.
    #[must_use]
    pub const fn accepted(self) -> bool {
        matches!(self, Self::Same | Self::First | Self::Newer)
    }

    /// The name the C++ codec and the shared cases use.
    #[must_use]
    pub const fn name(self) -> &'static str {
        match self {
            Self::Same => "Same",
            Self::First => "First",
            Self::Newer => "Newer",
            Self::WrongHistory => "WrongHistory",
            Self::Stale => "Stale",
            Self::Twin => "Twin",
            Self::Unmanaged => "Unmanaged",
        }
    }
}

/// Which venue a consumer follows, and which start of it. This is all the
/// state the rules need. A consumer that keeps anything across its own
/// restart keeps this with it (rule 6).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
pub struct Following {
    /// The history expected, and the highest generation of it seen.
    /// [`VenueId::NONE`]: no history is expected. A history with
    /// generation 0 is one that is configured and has not been seen yet.
    pub venue: VenueId,
    /// The epoch of that generation: with `venue`, one start and no other.
    /// Zero: not known.
    pub epoch: u64,
    /// Whether any start has been accepted. Until one has, a consumer with
    /// no history configured takes the first venue it accepts as its own.
    pub started: bool,
    /// Rule 7. Tests, benchmarks and a closed lab set it.
    pub allow_unmanaged: bool,
}

impl Following {
    /// A consumer that expects `history`, and has seen nothing of it yet.
    /// The generation of `history` is its floor: zero if none was kept.
    #[must_use]
    pub const fn expecting(history: VenueId) -> Self {
        Self {
            venue: history,
            epoch: 0,
            started: false,
            allow_unmanaged: false,
        }
    }

    /// What to make of a venue that names itself `seen` under
    /// `seen_epoch`. Changes nothing.
    ///
    /// An epoch of zero names no start and is never taken for a twin.
    /// Epochs of an unmanaged venue are not compared at all: nothing
    /// orders them, and no fencing is promised there.
    #[must_use]
    pub const fn judge(&self, seen: &VenueId, seen_epoch: u64) -> Verdict {
        if !seen.managed() {
            if self.venue.managed() {
                return Verdict::WrongHistory;
            }
            if !self.allow_unmanaged {
                return Verdict::Unmanaged;
            }
            return if self.started {
                Verdict::Same
            } else {
                Verdict::First
            };
        }
        if !self.venue.managed() {
            // With no history expected, the first venue accepted is the
            // one followed. If that was an unmanaged one, this is another
            // venue.
            return if self.started {
                Verdict::WrongHistory
            } else {
                Verdict::First
            };
        }
        if !seen.same_history(&self.venue) {
            return Verdict::WrongHistory;
        }
        if seen.generation < self.venue.generation {
            return Verdict::Stale;
        }
        if seen.generation > self.venue.generation {
            return if self.started {
                Verdict::Newer
            } else {
                Verdict::First
            };
        }
        if self.epoch != 0 && seen_epoch != 0 && seen_epoch != self.epoch {
            return Verdict::Twin;
        }
        if self.started {
            Verdict::Same
        } else {
            Verdict::First
        }
    }

    /// [`Following::judge`], and follow the start if the answer is yes. A
    /// refusal changes nothing.
    pub const fn take(&mut self, seen: &VenueId, seen_epoch: u64) -> Verdict {
        let verdict = self.judge(seen, seen_epoch);
        if !verdict.accepted() {
            return verdict;
        }
        if matches!(verdict, Verdict::Same) {
            // The same start. Learn its epoch if it was not known.
            if self.epoch == 0 {
                self.epoch = seen_epoch;
            }
        } else {
            self.venue = *seen;
            self.epoch = seen_epoch;
        }
        self.started = true;
        verdict
    }
}

#[cfg(test)]
mod tests {
    use super::{Following, Verdict};
    use crate::types::VenueId;

    const fn venue(generation: u64) -> VenueId {
        VenueId {
            history_high: 1,
            history_low: 2,
            generation,
        }
    }

    #[test]
    fn a_consumer_through_a_restart_an_old_venue_and_a_twin() {
        let mut follows = Following::default();
        assert_eq!(follows.take(&venue(1), 11), Verdict::First);
        assert_eq!(follows.take(&venue(1), 11), Verdict::Same);
        assert_eq!(follows.take(&venue(2), 22), Verdict::Newer);
        assert_eq!(follows.venue, venue(2));
        assert_eq!(follows.epoch, 22);

        // The venue that was replaced is still running somewhere.
        assert_eq!(follows.take(&venue(1), 11), Verdict::Stale);
        // Somebody started a copy of the new one.
        assert_eq!(follows.take(&venue(2), 33), Verdict::Twin);
        // The one it follows is still the one it follows.
        assert_eq!(follows.take(&venue(2), 22), Verdict::Same);
        assert_eq!(follows.epoch, 22);
    }

    #[test]
    fn judging_changes_nothing_and_a_refusal_changes_nothing() {
        let mut follows = Following {
            venue: venue(3),
            epoch: 100,
            started: true,
            allow_unmanaged: false,
        };
        let before = follows;
        assert_eq!(follows.judge(&venue(4), 200), Verdict::Newer);
        assert_eq!(follows, before);
        assert_eq!(follows.take(&venue(2), 50), Verdict::Stale);
        assert_eq!(follows.take(&venue(3), 101), Verdict::Twin);
        assert_eq!(follows.take(&VenueId::NONE, 100), Verdict::WrongHistory);
        assert_eq!(follows, before);
    }

    #[test]
    fn expecting_a_history_refuses_every_other_from_the_start() {
        let mut follows = Following::expecting(venue(0));
        let other = VenueId {
            history_high: 1,
            history_low: 3,
            generation: 1,
        };
        assert_eq!(follows.take(&other, 5), Verdict::WrongHistory);
        assert!(!follows.started);
        assert_eq!(follows.take(&venue(1), 5), Verdict::First);
        assert!(follows.started);
    }

    #[test]
    fn verdicts_have_names_and_three_of_them_are_yes() {
        let names: Vec<&str> = Verdict::ALL.iter().map(|verdict| verdict.name()).collect();
        assert_eq!(
            names,
            [
                "Same",
                "First",
                "Newer",
                "WrongHistory",
                "Stale",
                "Twin",
                "Unmanaged"
            ]
        );
        for (number, verdict) in Verdict::ALL.iter().enumerate() {
            assert_eq!(*verdict as usize, number);
        }
        let yes = Verdict::ALL
            .iter()
            .filter(|verdict| verdict.accepted())
            .count();
        assert_eq!(yes, 3);
    }
}
