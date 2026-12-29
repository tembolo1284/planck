#include "planck/wire/types.hpp"

#include <array>
#include <utility>

namespace planck::wire {

namespace {

constexpr std::array<std::string_view, kRejectCodeCount> kRejectNames{
    "None",        "InvalidQuantity", "PriceOutOfBand", "NotFillable", "BookFull",
    "UnknownOrder", "UnknownSymbol",  "Malformed",      "NotLoggedIn", "Busy",
};

static_assert(std::to_underlying(RejectCode::Busy) + 1 == kRejectCodeCount);
static_assert(kRejectNames[std::to_underlying(RejectCode::UnknownSymbol)] == "UnknownSymbol");
static_assert(kRejectNames[std::to_underlying(RejectCode::Busy)] == "Busy");

}  // namespace

std::string_view to_string(MsgType type) noexcept {
    switch (type) {
        case MsgType::None:
            return "None";
        case MsgType::LoginRequest:
            return "LoginRequest";
        case MsgType::LoginAccepted:
            return "LoginAccepted";
        case MsgType::LoginRejected:
            return "LoginRejected";
        case MsgType::Heartbeat:
            return "Heartbeat";
        case MsgType::Logout:
            return "Logout";
        case MsgType::NewOrder:
            return "NewOrder";
        case MsgType::CancelOrder:
            return "CancelOrder";
        case MsgType::OrderAccepted:
            return "OrderAccepted";
        case MsgType::OrderRejected:
            return "OrderRejected";
        case MsgType::Executed:
            return "Executed";
        case MsgType::Canceled:
            return "Canceled";
        case MsgType::CancelRejected:
            return "CancelRejected";
        case MsgType::MdAddOrder:
            return "MdAddOrder";
        case MsgType::MdExecuted:
            return "MdExecuted";
        case MsgType::MdDeleted:
            return "MdDeleted";
        case MsgType::SnapshotRequest:
            return "SnapshotRequest";
        case MsgType::ReplayRequest:
            return "ReplayRequest";
        case MsgType::SnapshotBegin:
            return "SnapshotBegin";
        case MsgType::SnapshotEnd:
            return "SnapshotEnd";
        case MsgType::ReplayBegin:
            return "ReplayBegin";
        case MsgType::RecoveryRejected:
            return "RecoveryRejected";
    }
    return "Unknown";
}

std::string_view to_string(RejectCode code) noexcept {
    const std::size_t index = std::to_underlying(code);
    if (index >= kRejectNames.size()) {
        return "Unknown";
    }
    return kRejectNames[index];
}

std::string_view to_string(RecoveryRejectReason reason) noexcept {
    switch (reason) {
        case RecoveryRejectReason::UnsupportedVersion:
            return "UnsupportedVersion";
        case RecoveryRejectReason::UnknownStream:
            return "UnknownStream";
        case RecoveryRejectReason::TooOld:
            return "TooOld";
        case RecoveryRejectReason::TooMany:
            return "TooMany";
        case RecoveryRejectReason::Busy:
            return "Busy";
        case RecoveryRejectReason::NotReady:
            return "NotReady";
        case RecoveryRejectReason::NotYet:
            return "NotYet";
    }
    return "Unknown";
}

std::string_view to_string(LoginRejectReason reason) noexcept {
    switch (reason) {
        case LoginRejectReason::BadCredentials:
            return "BadCredentials";
        case LoginRejectReason::AlreadyLoggedIn:
            return "AlreadyLoggedIn";
        case LoginRejectReason::UnsupportedVersion:
            return "UnsupportedVersion";
        case LoginRejectReason::ServerFull:
            return "ServerFull";
        case LoginRejectReason::BadSequence:
            return "BadSequence";
        case LoginRejectReason::WrongVenue:
            return "WrongVenue";
        case LoginRejectReason::StaleVenue:
            return "StaleVenue";
        case LoginRejectReason::TwinVenue:
            return "TwinVenue";
    }
    return "Unknown";
}

}  // namespace planck::wire
