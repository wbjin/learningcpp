// Implement a bounded FIFO for memory requests. Several producer threads may
// call push concurrently. Exactly one consumer calls pop. All threads finish
// before the queue is destroyed.
//
// Capacity is the usable number of slots. Store requests by value in a
// preallocated ring. A zero-capacity ring rejects all pushes.
// push(request): append and return true, or return false if full.
// pop(): remove and return the oldest request, or return nullopt if empty.
// Failed operations leave the queue unchanged. Never wait for space or data.
//
// Preserve the order of non-overlapping pushes. Overlapping pushes may appear
// in either order. Deliver every accepted request exactly once.
// For a first version, you may serialize producers with one mutex. Keep pop
// independent of that mutex. Do not allocate during push or pop.
// Follow-up: if producers can reserve slots independently, how do you tell
// the consumer that the payload in its particular slot is ready?
//
// Build: c++ -std=c++20 -O2 -pthread mpsc-ring-buffer.cpp -o /tmp/mpsc-ring
// Run:   /tmp/mpsc-ring

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

struct MemoryRequest {
	std::uint64_t address;
	std::size_t byte_count;
	bool operator==(const MemoryRequest&) const = default;
};

class MpscRequestQueue {
public:
	explicit MpscRequestQueue(std::size_t capacity)
	  : queue_(capacity),
	    size_ {0},
	    capacity_ {capacity} {}

	bool push(MemoryRequest request) {
		std::lock_guard lock(producer_lock_);
		if (size_.load(std::memory_order_acquire) == capacity_) return false;

		queue_.at(end_) = std::move(request);
		end_            = (end_ + 1) % capacity_;
		size_.fetch_add(1, std::memory_order_release);
		return true;
	}

	std::optional<MemoryRequest> pop() {
		// acquire produers published write (size and slot)
		if (size_.load(std::memory_order_acquire) == 0) return std::nullopt;

		auto res = std::move(queue_.at(start_));
		start_   = (start_ + 1) % capacity_;
		// when consumer producer slot overlaps, need to ensure old slot value is read instead of new
		// slot written by producer
		size_.fetch_sub(1, std::memory_order_release);
		return res;
	}

private:
	static constexpr std::size_t cache_line_size {64};
	std::vector<MemoryRequest> queue_ {};
	std::mutex producer_lock_ {};
	std::atomic<std::size_t> size_ {};
	const std::size_t capacity_ {};
	alignas(cache_line_size) std::size_t start_ {};
	alignas(cache_line_size) std::size_t end_ {};
};

void check(bool passed, const char* message) {
	if (!passed) {
		std::cerr << "FAIL: " << message << '\n';
		std::exit(1);
	}
}

int main() {
	const MemoryRequest a {64, 4}, b {128, 8}, c {256, 16};
	MpscRequestQueue zero(0);
	check(!zero.push(a) && !zero.pop(), "zero capacity");

	MpscRequestQueue two(2);
	check(!two.pop(), "initially empty");
	check(two.push(a) && two.push(b) && !two.push(c), "exact usable capacity");
	check(two.pop() == a && two.push(c), "reuse a freed slot");
	check(two.pop() == b && two.pop() == c && !two.pop(), "FIFO across wraparound");

	// Both producers attempt one push. Nobody consumes until both finish.
	MpscRequestQueue one(1);
	std::atomic<bool> go {false};
	auto compete = [&](MemoryRequest request, bool& accepted) {
		while (!go.load()) std::this_thread::yield();
		accepted = one.push(request);
	};
	bool accepted_a = false, accepted_b = false;
	std::thread first([&] { compete(a, accepted_a); });
	std::thread second([&] { compete(b, accepted_b); });
	go.store(true);
	first.join();
	second.join();
	check(accepted_a != accepted_b, "only one producer gets the last slot");
	check(one.pop() == (accepted_a ? a : b) && !one.pop(), "deliver the winning request");

	// Encode the producer ID and its sequence number in each request. The
	// interleaving is unpredictable, but each producer's order is known.
	constexpr std::size_t producers = 4, per_producer = 10000;
	MpscRequestQueue ring(7);
	std::array<std::thread, producers> workers;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	for (std::size_t id = 0; id < producers; ++id) {
		workers[id] = std::thread([&, id] {
			for (std::size_t seq = 0; seq < per_producer; ++seq) {
				while (!ring.push({id, seq})) {
					check(std::chrono::steady_clock::now() < deadline, "producer timed out");
					std::this_thread::yield();
				}
			}
		});
	}

	std::array<std::size_t, producers> next {};
	for (std::size_t received = 0; received < producers * per_producer;) {
		if (auto item = ring.pop()) {
			check(item->address < producers, "valid producer ID");
			auto& expected = next[item->address];
			check(
			  expected < per_producer && item->byte_count == expected,
			  "deliver each producer's requests once, in order"
			);
			++expected;
			++received;
		} else {
			check(std::chrono::steady_clock::now() < deadline, "consumer timed out");
			std::this_thread::yield();
		}
	}
	for (auto& worker : workers) worker.join();
	check(!ring.pop(), "no extra requests");
	std::cout << "All tests passed\n";
}
