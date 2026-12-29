/// Spreads packets that become ready many at a time, so that they leave at the pace they are played.
struct PacketPacer {
    private let interval: Double
    private var nextSend = 0.0

    /// Times are in seconds. Sends 1% faster than real time, so that a delay does not stay forever.
    init(packetDuration: Double) {
        interval = packetDuration * 0.99
    }

    /// How many of the `queued` packets have to leave now. Catches up if it is called late.
    mutating func due(now: Double, queued: Int) -> Int {
        var count = 0
        while count < queued, nextSend <= now {
            nextSend += interval
            count += 1
        }
        // With nothing left to send, time passes without building up a claim to send more later.
        if count == queued { nextSend = max(nextSend, now) }
        return count
    }
}

/// Picks the times that signed packets carry, in microseconds since 1970.
struct SignedClock {
    /// `ReplayGuard::kMaxClockDifferenceUs` in `net_auth.h`
    static let maxClockDifferenceUs: UInt64 = 5 * 60 * 1_000_000
    private static let saveAheadUs: UInt64 = 5 * 1_000_000

    private var last: UInt64
    private var savedUntil: UInt64

    /// `last` is what `takeValueToSave` returned in an earlier launch, or 0.
    init(last: UInt64) {
        self.last = last
        savedUntil = last
    }

    /// The same as `NextSignedTime` in `net_auth.h`: rises with every packet, also when the clock was
    /// set back, but stays close enough to the clock for receivers to accept it.
    mutating func next(now: UInt64) -> UInt64 {
        if last > now, last - now >= Self.maxClockDifferenceUs {
            last = now
            savedUntil = 0
        } else {
            last = max(last + 1, now)
        }
        return last
    }

    /// A time that no packet has reached yet, whenever the one saved before is used up.
    mutating func takeValueToSave() -> UInt64? {
        guard last >= savedUntil else { return nil }
        savedUntil = last + Self.saveAheadUs
        return savedUntil
    }
}
