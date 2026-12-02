var counter: UInt64 = 0

for _ in 0..<60 {
    counter += 1
    print ("counter = \(counter)")
    try await Task.sleep (for: .seconds (1))
}