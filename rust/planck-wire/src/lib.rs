//! The planck wire protocol in Rust.
//!
//! A second implementation of `include/planck/wire/`, for programs that
//! talk to a planck venue without linking any C++: a feed handler, an
//! order entry client, a drop copy reader. `docs/protocol.md` is the
//! specification.
//!
//! Every message is a fixed-size little-endian struct that starts with a
//! four-byte header. Each one here has `to_bytes`, and `encode` and
//! `decode` through [`Message`]. `decode` is the trust boundary: it
//! checks the header, every enum and every reserved byte, so a value that
//! exists is one the rest of a program may rely on.
//!
//! - [`order_entry`] is the TCP side. Cut the byte stream into messages
//!   with [`next_frame`], then [`VenueMessage::decode`].
//! - [`market_data`] is the UDP side. Hand each datagram to
//!   [`Packet::parse`].
//! - [`recovery`] is how a subscriber gets a snapshot of the books or the
//!   messages it missed, over TCP. Cut the stream with [`next_frame`],
//!   then [`RecoveryMessage::decode`].
//! - [`following`] is how a consumer decides whether the venue that has
//!   just spoken is the one it follows. Hand [`Following::take`] the
//!   [`VenueId`] and the epoch from each of the three above.
//!
//! Nothing here allocates, does I/O or uses `unsafe`.
//!
//! The tests in `tests/golden.rs` read the files under
//! `tests/fixtures/wire/` at the top of the repository. The C++ test
//! `tests/unit/wire_fixture_test.cpp` checks the same files, so the two
//! codecs cannot drift apart without one of them failing.

#![forbid(unsafe_code)]

mod codec;
pub mod error;
pub mod following;
pub mod frame;
pub mod market_data;
pub mod order_entry;
pub mod recovery;
pub mod types;

pub use codec::Message;
pub use error::WireError;
pub use following::{Following, Verdict};
pub use frame::{Frame, next_frame};
pub use market_data::{MdAddOrder, MdDeleted, MdExecuted, MdMessage, Packet, PacketHeader};
pub use order_entry::{
    CancelOrder, CancelRejected, Canceled, Executed, Heartbeat, LoginAccepted, LoginRejected,
    LoginRequest, Logout, NewOrder, OrderAccepted, OrderRejected, VenueMessage,
};
pub use recovery::{
    RecoveryMessage, RecoveryRejected, ReplayBegin, ReplayRequest, SnapshotBegin, SnapshotEnd,
    SnapshotRequest,
};
pub use types::{
    CancelReason, Liquidity, LoginRejectReason, MsgType, OrderType, RecoveryRejectReason,
    RejectCode, Side, TimeInForce, VenueId,
};

/// `wire::kProtocolVersion`. A venue refuses a login that names another,
/// and a subscriber drops a datagram that carries another.
///
/// Version 5 put the venue's identity on the wire: a [`VenueId`] and an
/// epoch in every datagram, at login and at the head of every recovery
/// answer. `docs/wire_v5.md` says what a consumer must do with them.
pub const PROTOCOL_VERSION: u16 = 5;

/// Size of the header every message starts with.
pub const HEADER_SIZE: usize = 4;

/// The largest message. A buffer of this size holds any one of them.
pub const MAX_MESSAGE_SIZE: usize = 64;

/// The largest report: a message the venue numbers for a session. Only
/// the two login messages are larger.
pub const MAX_REPORT_SIZE: usize = 48;

/// The largest market data datagram a venue sends.
pub const MAX_DATAGRAM_SIZE: usize = 1400;
