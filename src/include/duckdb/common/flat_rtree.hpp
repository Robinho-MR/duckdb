//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/flat_rtree.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/vector.hpp"

#include <algorithm>
#include <limits>

namespace duckdb {

//! The search state of a FlatRTree lookup
class FlatRTreeScanState {
	template <class T>
	friend class FlatRTree;

public:
	bool IsExhausted() const {
		return exhausted;
	}

private:
	//! The internal nodes left to search, in breadth-first order
	unsafe_vector<idx_t> search_queue;
	idx_t search_queue_head = 0;
	unsafe_vector<float> search_box;
	idx_t entry_beg = 0;
	idx_t entry_pos = 0;
	bool exhausted = true;
};

//! A static, packed R-tree over boxes of `dims` dimensions with float bounds. Each leaf ("slot") carries a payload.
//! A box is given as `2 * dims` floats: the minimum of every dimension, then the maximum of every dimension.
//! Boxes are closed: boxes that touch intersect.
//!  1. Construct the tree with a capacity.
//!  2. Fill slots [0, count) with Set(). Slots with an empty box (min > max) are kept, but never match.
//!  3. Call Build(count) to sort the leaves along a Hilbert curve and pack the internal nodes.
//!  4. Search with InitScan() + Lookup().
template <class T>
class FlatRTree {
public:
	FlatRTree(idx_t dims_p, idx_t capacity_p, idx_t node_size_p)
	    : dims(dims_p), stride(2 * dims_p), capacity(capacity_p), node_size(node_size_p) {
		D_ASSERT(dims > 0);
		D_ASSERT(node_size > 1);
		ComputeLayerBounds(capacity, node_size, layer_bounds);
		const auto nodes = layer_bounds.back();
		idx_array.resize(nodes);
		value_array.resize(capacity);
		box_array.resize(nodes * stride);
		tree_box.resize(stride);
		SetEmpty(tree_box.data());
	}

	idx_t Dimensions() const {
		return dims;
	}

	//! The number of items in the tree (only valid after Build())
	idx_t Count() const {
		return item_count;
	}

	//! The box covering all items in the tree (only valid after Build())
	const float *Bounds() const {
		return tree_box.data();
	}

	//! Set the box and payload of a leaf slot
	void Set(idx_t slot, const float *box, const T &value) {
		D_ASSERT(slot < capacity);
		std::copy(box, box + stride, BoxAt(slot));
		value_array[slot] = value;
	}

	//! Build the tree over slots [0, count)
	void Build(idx_t count) {
		D_ASSERT(count <= capacity);
		item_count = count;
		ComputeLayerBounds(item_count, node_size, layer_bounds);

		SetEmpty(tree_box.data());
		for (idx_t i = 0; i < item_count; i++) {
			idx_array[i] = i;
			Union(tree_box.data(), BoxAt(i));
		}
		if (item_count == 0) {
			return;
		}
		if (item_count <= node_size) {
			// A single root node
			idx_array[item_count] = 0;
			std::copy(tree_box.begin(), tree_box.end(), BoxAt(item_count));
			return;
		}

		// Sort the leaves along the Hilbert curve through the centers of their boxes
		const idx_t bits = MinValue<idx_t>(16, 32 / dims);
		const auto max_cell = static_cast<float>((idx_t(1) << bits) - 1);
		unsafe_vector<float> scale(dims);
		for (idx_t d = 0; d < dims; d++) {
			const auto extent = tree_box[dims + d] - tree_box[d];
			scale[d] = extent > 0 ? max_cell / extent : 0.0f;
		}
		unsafe_vector<uint32_t> cells(dims);
		curve.resize(item_count);
		for (idx_t i = 0; i < item_count; i++) {
			const auto box = BoxAt(i);
			if (IsEmpty(box)) {
				// Empty boxes go last, into nodes of their own
				curve[i] = NumericLimits<uint32_t>::Maximum();
				continue;
			}
			for (idx_t d = 0; d < dims; d++) {
				const auto center = (box[d] + box[dims + d]) / 2 - tree_box[d];
				const auto cell = scale[d] * center;
				// NaN and negative go to cell 0
				cells[d] = cell >= 0 ? static_cast<uint32_t>(MinValue(cell, max_cell)) : 0;
			}
			curve[i] = HilbertIndex(cells.data(), bits);
		}
		Sort(0, item_count - 1);
		curve.clear();
		curve.shrink_to_fit();

		// Pack the internal nodes, layer by layer
		idx_t position = item_count;
		idx_t entry_idx = 0;
		for (idx_t layer_idx = 0; layer_idx + 1 < layer_bounds.size(); layer_idx++) {
			const auto entry_end = layer_bounds[layer_idx];
			while (entry_idx < entry_end) {
				const auto node_idx = entry_idx;
				auto node_box = BoxAt(position);
				SetEmpty(node_box);
				for (idx_t child_idx = 0; child_idx < node_size && entry_idx < entry_end; child_idx++, entry_idx++) {
					Union(node_box, BoxAt(entry_idx));
				}
				idx_array[position] = node_idx;
				position++;
			}
		}
	}

	void InitScan(FlatRTreeScanState &state, const float *box) const {
		state.search_queue.clear();
		state.search_queue_head = 0;
		state.search_box.assign(box, box + stride);
		if (item_count == 0 || IsEmpty(box)) {
			state.exhausted = true;
			return;
		}
		// The root node is the last entry of the top layer
		state.entry_beg = layer_bounds.back() - 1;
		state.entry_pos = state.entry_beg;
		state.exhausted = false;
	}

	//! Calls `callback(value)` for each leaf whose box intersects the search box. When the callback returns true, the
	//! lookup yields, and calling Lookup() again resumes it.
	template <class CALLBACK>
	void Lookup(FlatRTreeScanState &state, CALLBACK &&callback) const {
		if (state.exhausted) {
			return;
		}
		const auto search_box = state.search_box.data();
		while (true) {
			const auto entry_end = MinValue(state.entry_beg + node_size, UpperBound(state.entry_beg));
			while (state.entry_pos < entry_end) {
				if (!Intersects(search_box, BoxAt(state.entry_pos))) {
					state.entry_pos++;
					continue;
				}
				bool yield = false;
				if (state.entry_beg >= item_count) {
					// Internal node
					state.search_queue.push_back(idx_array[state.entry_pos]);
				} else {
					yield = callback(value_array[idx_array[state.entry_pos]]);
				}
				state.entry_pos++;
				if (yield) {
					return;
				}
			}
			if (state.search_queue_head == state.search_queue.size()) {
				state.exhausted = true;
				return;
			}
			state.entry_beg = state.search_queue[state.search_queue_head++];
			state.entry_pos = state.entry_beg;
		}
	}

	//! The approximate memory used by the tree
	idx_t GetMemorySize() const {
		return idx_array.size() * sizeof(idx_t) + value_array.size() * sizeof(T) + box_array.size() * sizeof(float);
	}

private:
	float *BoxAt(idx_t entry) {
		return box_array.data() + entry * stride;
	}
	const float *BoxAt(idx_t entry) const {
		return box_array.data() + entry * stride;
	}

	void SetEmpty(float *box) const {
		for (idx_t d = 0; d < dims; d++) {
			box[d] = std::numeric_limits<float>::infinity();
			box[dims + d] = -std::numeric_limits<float>::infinity();
		}
	}

	bool IsEmpty(const float *box) const {
		for (idx_t d = 0; d < dims; d++) {
			if (!(box[d] <= box[dims + d])) {
				return true;
			}
		}
		return false;
	}

	void Union(float *target, const float *box) const {
		if (IsEmpty(box)) {
			return;
		}
		for (idx_t d = 0; d < dims; d++) {
			target[d] = MinValue(target[d], box[d]);
			target[dims + d] = MaxValue(target[dims + d], box[dims + d]);
		}
	}

	bool Intersects(const float *lhs, const float *rhs) const {
		for (idx_t d = 0; d < dims; d++) {
			if (!(lhs[d] <= rhs[dims + d] && rhs[d] <= lhs[dims + d])) {
				return false;
			}
		}
		return true;
	}

	//! The position of a cell on the Hilbert curve of `dims` dimensions with `bits` bits per dimension.
	//! See John Skilling, "Programming the Hilbert curve", AIP Conference Proceedings 707, 2004.
	uint32_t HilbertIndex(uint32_t *x, idx_t bits) const {
		if (dims == 1) {
			return x[0];
		}
		const uint32_t top = uint32_t(1) << (bits - 1);
		for (uint32_t q = top; q > 1; q >>= 1) {
			const uint32_t p = q - 1;
			for (idx_t i = 0; i < dims; i++) {
				if (x[i] & q) {
					x[0] ^= p;
				} else {
					const uint32_t t = (x[0] ^ x[i]) & p;
					x[0] ^= t;
					x[i] ^= t;
				}
			}
		}
		for (idx_t i = 1; i < dims; i++) {
			x[i] ^= x[i - 1];
		}
		uint32_t t = 0;
		for (uint32_t q = top; q > 1; q >>= 1) {
			if (x[dims - 1] & q) {
				t ^= q - 1;
			}
		}
		for (idx_t i = 0; i < dims; i++) {
			x[i] ^= t;
		}
		uint32_t result = 0;
		for (idx_t b = bits; b > 0; b--) {
			for (idx_t i = 0; i < dims; i++) {
				result = (result << 1) | ((x[i] >> (b - 1)) & 1);
			}
		}
		return result;
	}

	void Swap(idx_t lhs, idx_t rhs) {
		std::swap(curve[lhs], curve[rhs]);
		std::swap(idx_array[lhs], idx_array[rhs]);
		std::swap_ranges(BoxAt(lhs), BoxAt(lhs) + stride, BoxAt(rhs));
	}

	void Sort(idx_t l_idx, idx_t r_idx) {
		while (l_idx < r_idx) {
			const auto pivot = curve[(l_idx + r_idx) >> 1];
			auto pivot_l = l_idx - 1;
			auto pivot_r = r_idx + 1;
			while (true) {
				do {
					++pivot_l;
				} while (curve[pivot_l] < pivot);
				do {
					--pivot_r;
				} while (curve[pivot_r] > pivot);
				if (pivot_l >= pivot_r) {
					break;
				}
				Swap(pivot_l, pivot_r);
			}
			// Recurse into the smaller half and loop on the larger one, which bounds the stack depth
			if (pivot_r - l_idx < r_idx - pivot_r) {
				Sort(l_idx, pivot_r);
				l_idx = pivot_r + 1;
			} else {
				Sort(pivot_r + 1, r_idx);
				r_idx = pivot_r;
			}
		}
	}

	//! The cumulative per-layer node counts for the given item count
	static void ComputeLayerBounds(idx_t item_count, idx_t node_size, unsafe_vector<idx_t> &layer_bounds) {
		layer_bounds.clear();
		idx_t count = item_count;
		idx_t nodes = item_count;
		layer_bounds.push_back(nodes);
		if (item_count == 0) {
			return;
		}
		do {
			count = (count + node_size - 1) / node_size;
			nodes += count;
			layer_bounds.push_back(nodes);
		} while (count > 1);
	}

	idx_t UpperBound(idx_t node_idx) const {
		const auto it = std::upper_bound(layer_bounds.begin(), layer_bounds.end(), node_idx);
		if (it == layer_bounds.end()) {
			return layer_bounds.back();
		}
		return *it;
	}

private:
	idx_t dims;
	idx_t stride;
	idx_t capacity;
	idx_t node_size;
	idx_t item_count = 0;
	unsafe_vector<idx_t> layer_bounds;
	unsafe_vector<idx_t> idx_array;
	unsafe_vector<T> value_array;
	unsafe_vector<float> box_array;
	unsafe_vector<float> tree_box;
	unsafe_vector<uint32_t> curve;
};

} // namespace duckdb
