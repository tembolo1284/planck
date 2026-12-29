//! The header's type codes and the enums that travel as single bytes.
//!
//! The numbers are those of `include/planck/wire/types.hpp` and
//! `include/planck/core/types.hpp`.

use crate::codec::Field;

/// Declare an enum that is one byte on the wire.
macro_rules! wire_enum {
    (
        $(#[$meta:meta])*
        $name:ident {
            $( $(#[$variant_meta:meta])* $variant:ident = $value:literal ),+ $(,)?
        }
    ) => {
        $(#[$meta])*
        #[repr(u8)]
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
        pub enum $name {
            $( $(#[$variant_meta])* $variant = $value, )+
        }

        impl $name {
            /// The value for this byte, if it is one of the enum's.
            #[must_use]
            pub const fn from_u8(value: u8) -> Option<Self> {
                match value {
                    $( $value => Some(Self::$variant), )+
                    _ => None,
                }
            }

            /// The byte that goes on the wire.
            #[must_use]
            pub const fn as_u8(self) -> u8 {
                self as u8
            }

            /// The name, as the C++ `to_string` gives it.
            #[must_use]
            pub const fn name(self) -> &'static str {
                match self {
                    $( Self::$variant => stringify!($variant), )+
                }
            }
        }

        impl Field for $name {
            const SIZE: usize = 1;

            fn put(self, out: &mut [u8]) {
                out[0] = self.as_u8();
            }

            fn get(bytes: &[u8]) -> Option<Self> {
                Self::from_u8(*bytes.first()?)
            }
        }
    };
}

wire_enum! {
    /// The third byte of every message: which message it is.
    MsgType {
        /// Client to venue.
        LoginRequest = 0x01,
        /// Venue to client.
        LoginAccepted = 0x02,
        /// Venue to client.
        LoginRejected = 0x03,
        /// Either way. Nobody answers one.
        Heartbeat = 0x04,
        /// Either way.
        Logout = 0x05,
        /// Client to venue.
        NewOrder = 0x10,
        /// Client to venue.
        CancelOrder = 0x11,
        /// Venue to client. A report.
        OrderAccepted = 0x20,
        /// Venue to client. A report.
        OrderRejected = 0x21,
        /// Venue to client. A report.
        Executed = 0x22,
        /// Venue to client. A report.
        Canceled = 0x23,
        /// Venue to client. A report.
        CancelRejected = 0x24,
        /// Market data.
        MdAddOrder = 0x40,
        /// Market data.
        MdExecuted = 0x41,
        /// Market data.
        MdDeleted = 0x42,
        /// Recovery, subscriber to venue.
        SnapshotRequest = 0x50,
        /// Recovery, subscriber to venue.
        ReplayRequest = 0x51,
        /// Recovery, venue to subscriber.
        SnapshotBegin = 0x52,
        /// Recovery, venue to subscriber.
        SnapshotEnd = 0x53,
        /// Recovery, venue to subscriber.
        ReplayBegin = 0x54,
        /// Recovery, venue to subscriber.
        RecoveryRejected = 0x55,
    }
}

impl MsgType {
    /// Size in bytes of a message of this type, header included.
    #[must_use]
    pub const fn size(self) -> usize {
        match self {
            Self::Heartbeat | Self::Logout => 4,
            Self::LoginRejected | Self::SnapshotRequest | Self::RecoveryRejected => 8,
            Self::CancelOrder | Self::OrderRejected | Self::CancelRejected | Self::SnapshotEnd => {
                16
            }
            Self::MdDeleted | Self::ReplayRequest => 24,
            Self::NewOrder | Self::OrderAccepted | Self::Canceled | Self::MdAddOrder => 32,
            Self::MdExecuted => 40,
            Self::Executed => 48,
            Self::SnapshotBegin | Self::ReplayBegin => 56,
            Self::LoginRequest | Self::LoginAccepted => 64,
        }
    }

    /// True for the messages a venue numbers for a session. A client
    /// counts these, and nothing else, to know which report is which.
    #[must_use]
    pub const fn is_report(self) -> bool {
        matches!(
            self,
            Self::OrderAccepted
                | Self::OrderRejected
                | Self::Executed
                | Self::Canceled
                | Self::CancelRejected
        )
    }

    /// True for the six messages of market data recovery.
    #[must_use]
    pub const fn is_recovery(self) -> bool {
        matches!(
            self,
            Self::SnapshotRequest
                | Self::ReplayRequest
                | Self::SnapshotBegin
                | Self::SnapshotEnd
                | Self::ReplayBegin
                | Self::RecoveryRejected
        )
    }

    /// True for the three messages of the market data feed.
    #[must_use]
    pub const fn is_market_data(self) -> bool {
        matches!(self, Self::MdAddOrder | Self::MdExecuted | Self::MdDeleted)
    }
}

wire_enum! {
    /// `core::Side`.
    Side {
        Buy = 0,
        Sell = 1,
    }
}

wire_enum! {
    /// `core::OrderType`.
    OrderType {
        Limit = 0,
        Market = 1,
    }
}

wire_enum! {
    /// `core::TimeInForce`.
    TimeInForce {
        Day = 0,
        ImmediateOrCancel = 1,
        FillOrKill = 2,
    }
}

wire_enum! {
    /// Why an order or a cancel was refused.
    RejectCode {
        None = 0,
        InvalidQuantity = 1,
        PriceOutOfBand = 2,
        NotFillable = 3,
        BookFull = 4,
        UnknownOrder = 5,
        UnknownSymbol = 6,
        /// A field held a value outside its range.
        Malformed = 7,
        NotLoggedIn = 8,
        /// The venue is shedding load. Try again.
        Busy = 9,
    }
}

wire_enum! {
    /// Why an order left the book without being fully filled.
    CancelReason {
        UserRequested = 0,
        /// The remainder of an IOC or market order.
        Unfilled = 1,
        /// The owning session dropped.
        Disconnected = 2,
    }
}

wire_enum! {
    /// Which side of a fill the recipient was on.
    Liquidity {
        /// The order was resting.
        Maker = 0,
        /// The order crossed the spread.
        Taker = 1,
    }
}

wire_enum! {
    /// Why a login was refused.
    LoginRejectReason {
        BadCredentials = 0,
        AlreadyLoggedIn = 1,
        UnsupportedVersion = 2,
        ServerFull = 3,
        /// The client asked for reports from a number the venue has not
        /// reached.
        BadSequence = 4,
        /// The client expects another history: this is not the venue it
        /// wants.
        WrongVenue = 5,
        /// The client has seen a later generation of this history. This
        /// venue has been replaced.
        StaleVenue = 6,
        /// The client follows this history and this generation under
        /// another epoch. Two venues were started from one copy of the
        /// files, and this is not the one the client knows.
        TwinVenue = 7,
    }
}

wire_enum! {
    /// Why a recovery request was refused.
    RecoveryRejectReason {
        UnsupportedVersion = 0,
        UnknownStream = 1,
        /// The messages asked for are no longer held. Take a snapshot.
        TooOld = 2,
        /// More messages than the service gives for one request.
        TooMany = 3,
        /// Asked too often, or while the last answer was still being sent.
        Busy = 4,
        /// The service has no book it can vouch for just now.
        NotReady = 5,
        /// The messages asked for have not been published yet.
        NotYet = 6,
    }
}

/// Who a venue is: which history it writes, and which start of that
/// history this is. `wire::VenueId`.
///
/// All zero is an unmanaged venue, one started without `--identity`, or
/// "no venue in particular" where a client or a subscriber fills it in.
///
/// Whoever accepts what a venue says compares these. Another history is
/// another venue. The same history with a lower generation is a venue
/// that has been replaced. The same history and generation under another
/// epoch, which travels beside this in every message that has one, is a
/// twin started from a copy.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
pub struct VenueId {
    /// High half of the 128-bit history id.
    pub history_high: u64,
    /// Low half.
    pub history_low: u64,
    /// Which start of that history. Goes up by one at every start.
    pub generation: u64,
}

impl VenueId {
    /// Size on the wire.
    pub const SIZE: usize = 24;

    /// No venue: an unmanaged one, or none in particular.
    pub const NONE: Self = Self {
        history_high: 0,
        history_low: 0,
        generation: 0,
    };

    /// False for an unmanaged venue, and for "no venue in particular".
    #[must_use]
    pub const fn managed(&self) -> bool {
        (self.history_high | self.history_low) != 0
    }

    #[must_use]
    pub const fn same_history(&self, other: &Self) -> bool {
        self.history_high == other.history_high && self.history_low == other.history_low
    }

    /// A generation belongs to a history. Without one it must be zero.
    #[must_use]
    pub const fn well_formed(&self) -> bool {
        self.managed() || self.generation == 0
    }

    /// The identity as it goes on the wire.
    #[must_use]
    pub fn to_bytes(&self) -> [u8; Self::SIZE] {
        let mut out = [0u8; Self::SIZE];
        out[..8].copy_from_slice(&self.history_high.to_le_bytes());
        out[8..16].copy_from_slice(&self.history_low.to_le_bytes());
        out[16..].copy_from_slice(&self.generation.to_le_bytes());
        out
    }

    /// Read an identity. `None` if the bytes are not exactly
    /// [`VenueId::SIZE`] of them, or name a generation of no history.
    #[must_use]
    pub fn from_bytes(bytes: &[u8]) -> Option<Self> {
        let bytes: &[u8; Self::SIZE] = bytes.try_into().ok()?;
        let word = |at: usize| -> Option<u64> {
            Some(u64::from_le_bytes(bytes[at..at + 8].try_into().ok()?))
        };
        let id = Self {
            history_high: word(0)?,
            history_low: word(8)?,
            generation: word(16)?,
        };
        id.well_formed().then_some(id)
    }
}

impl Field for VenueId {
    const SIZE: usize = VenueId::SIZE;

    fn put(self, out: &mut [u8]) {
        out.copy_from_slice(&self.to_bytes());
    }

    fn get(bytes: &[u8]) -> Option<Self> {
        Self::from_bytes(bytes)
    }
}

#[cfg(test)]
mod venue_tests {
    use super::VenueId;

    #[test]
    fn a_generation_belongs_to_a_history() {
        assert!(!VenueId::NONE.managed());
        assert!(VenueId::NONE.well_formed());
        assert_eq!(VenueId::default(), VenueId::NONE);

        let adrift = VenueId {
            generation: 2,
            ..VenueId::NONE
        };
        assert!(!adrift.well_formed());
        assert_eq!(VenueId::from_bytes(&adrift.to_bytes()), None);

        let venue = VenueId {
            history_high: 7,
            history_low: 0,
            generation: 2,
        };
        assert!(venue.managed() && venue.well_formed());
        assert_eq!(VenueId::from_bytes(&venue.to_bytes()), Some(venue));
        assert_eq!(VenueId::from_bytes(&venue.to_bytes()[..23]), None);

        let later = VenueId {
            generation: 3,
            ..venue
        };
        assert!(venue.same_history(&later));
        assert_ne!(venue, later);

        // The two halves are one id: a difference in either is another
        // venue.
        let other = VenueId {
            history_high: 0,
            history_low: 7,
            generation: 2,
        };
        assert!(!venue.same_history(&other));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{MAX_MESSAGE_SIZE, MAX_REPORT_SIZE};

    #[test]
    fn every_type_code_round_trips_and_nothing_else_does() {
        let mut known = 0;
        for value in 0..=u8::MAX {
            if let Some(msg_type) = MsgType::from_u8(value) {
                assert_eq!(msg_type.as_u8(), value);
                assert!((4..=MAX_MESSAGE_SIZE).contains(&msg_type.size()));
                if msg_type.is_report() {
                    assert!(msg_type.size() <= MAX_REPORT_SIZE);
                }
                known += 1;
            }
        }
        assert_eq!(known, 21);
        assert_eq!(MsgType::from_u8(0), None);
    }

    #[test]
    fn reports_are_the_five_answers_to_orders() {
        let reports = (0..=u8::MAX)
            .filter_map(MsgType::from_u8)
            .filter(|msg_type| msg_type.is_report())
            .count();
        assert_eq!(reports, 5);
        assert!(!MsgType::LoginAccepted.is_report());
        assert!(!MsgType::Heartbeat.is_report());
    }

    #[test]
    fn recovery_is_six_messages_and_none_of_them_is_a_report() {
        let recovery: Vec<MsgType> = (0..=u8::MAX)
            .filter_map(MsgType::from_u8)
            .filter(|msg_type| msg_type.is_recovery())
            .collect();
        assert_eq!(recovery.len(), 6);
        assert!(recovery.iter().all(|msg_type| !msg_type.is_report()));
        assert!(recovery.iter().all(|msg_type| !msg_type.is_market_data()));
        assert!(!MsgType::MdAddOrder.is_recovery());
    }

    #[test]
    fn enums_refuse_the_first_value_past_their_end() {
        assert_eq!(Side::from_u8(2), None);
        assert_eq!(OrderType::from_u8(2), None);
        assert_eq!(TimeInForce::from_u8(3), None);
        assert_eq!(RejectCode::from_u8(10), None);
        assert_eq!(CancelReason::from_u8(3), None);
        assert_eq!(Liquidity::from_u8(2), None);
        assert_eq!(
            LoginRejectReason::from_u8(6),
            Some(LoginRejectReason::StaleVenue)
        );
        assert_eq!(
            LoginRejectReason::from_u8(7),
            Some(LoginRejectReason::TwinVenue)
        );
        assert_eq!(LoginRejectReason::from_u8(8), None);
        assert_eq!(RecoveryRejectReason::from_u8(7), None);
        assert_eq!(RejectCode::Busy.name(), "Busy");
    }
}
