import Darwin

@inline(never)
func dummyComputation(_ input: UInt64) async throws -> UInt64 {
    // Makes the function throwing, without using timers or I/O.
    try Task.checkCancellation()

    // Give the Swift concurrency runtime an opportunity to suspend
    // this task and resume it on a worker.
    await Task.yield()

    // Regular CPU computation.
    var x = input ^ 0x123456789abcdef0

    for i: UInt64 in 0..<2_000_000 {
        x = x &* 6364136223846793005
        x = x &+ i
        x ^= x >> 17
        x ^= x << 13
    }

    return x
}

var result: UInt64 = 0
for iteration in 0..<100 {
    print("before await: iteration \(iteration)")

    result = try await dummyComputation(
        UInt64(iteration) ^ result
    )

    print(
        "after await: iteration \(iteration), result = \(result)"
    )
}