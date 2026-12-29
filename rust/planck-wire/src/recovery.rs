//! Market data recovery, over TCP.
//!
//! A subscriber that starts late, or that has lost more of a stream than
//! it can do without, connects to the venue's recovery service and asks.
//! Two questions, each answered once:
//!
//! - [`SnapshotRequest`] is answered with [`SnapshotBegin`], one
//!   [`MdAddOrder`] for every resting order, then [`SnapshotEnd`].
//! - [`ReplayRequest`] is answered with [`ReplayBegin`], then `count`
//!   market data messages.
//!
//! Either can be answered with [`RecoveryRejected`] instead.
//!
//! A snapshot is the books of one stream as they stood after the feed
//! message numbered `last_sequence` and before the next. Its orders come
//! oldest first, so applying them in the order they arrive, as if each
//! were an `MdAddOrder` off the feed, puts the right order at the front of
//! every price. Then apply the feed from `last_sequence + 1`.
//!
//! Cut the byte stream into messages with [`crate::next_frame`], then
//! [`RecoveryMessage::decode`].

use crate::PROTOCOL_VERSION;
use crate::codec::{Message, message};
use crate::error::WireError;
use crate::frame::Frame;
use crate::market_data::{MdAddOrder, MdDeleted, MdExecuted};
use crate::types::{MsgType, RecoveryRejectReason, VenueId};

message! {
    /// Subscriber to venue: the books of one stream, as they are now.
    SnapshotRequest: 8 {
        4 => protocol_version: u16,
        6 => stream_id: u16,
    }
}

impl SnapshotRequest {
    /// A request for a stream, at this protocol version.
    #[must_use]
    pub const fn new(stream_id: u16) -> Self {
        Self {
            protocol_version: PROTOCOL_VERSION,
            stream_id,
        }
    }
}

message! {
    /// Subscriber to venue: feed messages it missed.
    ReplayRequest: 24 {
        4 => protocol_version: u16,
        6 => stream_id: u16,
        /// The feed sequence number of the first message wanted.
        8 => first_sequence: u64,
        /// How many are wanted.
        16 => count: u32,
    }
}

impl ReplayRequest {
    /// A request for `count` messages of a stream from `first_sequence`,
    /// at this protocol version.
    #[must_use]
    pub const fn new(stream_id: u16, first_sequence: u64, count: u32) -> Self {
        Self {
            protocol_version: PROTOCOL_VERSION,
            stream_id,
            first_sequence,
            count,
        }
    }
}

message! {
    /// Venue to subscriber: a snapshot follows.
    SnapshotBegin: 56 {
        4 => stream_id: u16,
        /// The snapshot holds the effect of every feed message up to and
        /// including this one. Zero for a stream that has published
        /// nothing.
        8 => last_sequence: u64,
        /// How many `MdAddOrder` messages follow, before `SnapshotEnd`.
        16 => orders: u32,
        /// The venue whose books these are.
        24 => venue: VenueId,
        /// Which start of that venue: the epoch its `LoginAccepted` and
        /// its datagrams carry.
        48 => epoch: u64,
    }
}

message! {
    /// Venue to subscriber: the snapshot is complete. Says again what
    /// `SnapshotBegin` said.
    SnapshotEnd: 16 {
        4 => stream_id: u16,
        8 => last_sequence: u64,
    }
}

message! {
    /// Venue to subscriber: the next `count` messages are the feed
    /// messages numbered from `first_sequence`, as they were published.
    /// `count` can be fewer than were asked for.
    ReplayBegin: 56 {
        4 => stream_id: u16,
        8 => first_sequence: u64,
        16 => count: u32,
        /// The venue that kept these messages.
        24 => venue: VenueId,
        /// Which start of that venue.
        48 => epoch: u64,
    }
}

message! {
    /// Venue to subscriber: no.
    RecoveryRejected: 8 {
        4 => reason: RecoveryRejectReason,
    }
}

/// Anything a venue sends on a recovery connection.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RecoveryMessage {
    SnapshotBegin(SnapshotBegin),
    SnapshotEnd(SnapshotEnd),
    ReplayBegin(ReplayBegin),
    Rejected(RecoveryRejected),
    /// In a snapshot, a resting order. In a replay, the feed message.
    Add(MdAddOrder),
    /// Only in a replay.
    Executed(MdExecuted),
    /// Only in a replay.
    Deleted(MdDeleted),
}

impl RecoveryMessage {
    /// Read the message in a frame from [`crate::next_frame`].
    ///
    /// # Errors
    ///
    /// [`WireError::WrongType`] for anything a recovery service does not
    /// send, with `expected` set to `SnapshotBegin` for want of a better
    /// answer. Otherwise whatever the message's own `decode` returns.
    pub fn decode(frame: Frame<'_>) -> Result<Self, WireError> {
        let bytes = frame.bytes;
        Ok(match frame.msg_type {
            MsgType::SnapshotBegin => Self::SnapshotBegin(SnapshotBegin::decode(bytes)?),
            MsgType::SnapshotEnd => Self::SnapshotEnd(SnapshotEnd::decode(bytes)?),
            MsgType::ReplayBegin => Self::ReplayBegin(ReplayBegin::decode(bytes)?),
            MsgType::RecoveryRejected => Self::Rejected(RecoveryRejected::decode(bytes)?),
            MsgType::MdAddOrder => Self::Add(MdAddOrder::decode(bytes)?),
            MsgType::MdExecuted => Self::Executed(MdExecuted::decode(bytes)?),
            MsgType::MdDeleted => Self::Deleted(MdDeleted::decode(bytes)?),
            got => {
                return Err(WireError::WrongType {
                    expected: MsgType::SnapshotBegin,
                    got,
                });
            }
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::next_frame;
    use crate::order_entry::Heartbeat;

    #[test]
    fn requests_carry_this_protocol_version() {
        assert_eq!(SnapshotRequest::new(3).protocol_version, PROTOCOL_VERSION);
        let replay = ReplayRequest::new(3, 100, 20);
        assert_eq!(replay.protocol_version, PROTOCOL_VERSION);
        assert_eq!(ReplayRequest::decode(&replay.to_bytes()), Ok(replay));
    }

    #[test]
    fn decode_refuses_a_reserved_byte_that_is_set() {
        let begin = SnapshotBegin {
            stream_id: 2,
            last_sequence: 9,
            orders: 0,
            venue: VenueId::NONE,
            epoch: 0,
        };
        let mut bytes = begin.to_bytes();
        bytes[6] = 1;
        assert_eq!(
            SnapshotBegin::decode(&bytes),
            Err(WireError::ReservedNotZero {
                message: MsgType::SnapshotBegin
            })
        );
        let mut bytes = ReplayRequest::new(2, 9, 1).to_bytes();
        bytes[23] = 1;
        assert_eq!(
            ReplayRequest::decode(&bytes),
            Err(WireError::ReservedNotZero {
                message: MsgType::ReplayRequest
            })
        );
    }

    #[test]
    fn an_answer_says_which_start_of_which_venue() {
        let venue = VenueId {
            history_high: 5,
            history_low: 6,
            generation: 2,
        };
        let replay = ReplayBegin {
            stream_id: 1,
            first_sequence: 10,
            count: 4,
            venue,
            epoch: 99,
        };
        let bytes = replay.to_bytes();
        assert_eq!(bytes.len(), 56);
        assert_eq!(ReplayBegin::decode(&bytes), Ok(replay));

        // A generation of no history is not an identity.
        let mut adrift = bytes;
        adrift[24..40].fill(0);
        assert_eq!(
            ReplayBegin::decode(&adrift),
            Err(WireError::BadField {
                message: MsgType::ReplayBegin,
                field: "venue",
            })
        );
    }

    #[test]
    fn a_reason_the_venue_does_not_have_is_refused() {
        let mut bytes = RecoveryRejected {
            reason: RecoveryRejectReason::Busy,
        }
        .to_bytes();
        bytes[4] = 7;
        assert!(RecoveryRejected::decode(&bytes).is_err());
    }

    #[test]
    fn a_recovery_connection_carries_nothing_from_order_entry() {
        let bytes = Heartbeat {}.to_bytes();
        let frame = next_frame(&bytes).unwrap().unwrap();
        assert_eq!(
            RecoveryMessage::decode(frame),
            Err(WireError::WrongType {
                expected: MsgType::SnapshotBegin,
                got: MsgType::Heartbeat,
            })
        );
    }
}
