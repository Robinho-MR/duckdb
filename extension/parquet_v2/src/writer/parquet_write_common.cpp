#include "writer/parquet_write_common.hpp"

namespace duckdb {
namespace parquet_v2 {
namespace writer {

//===--------------------------------------------------------------------===//
// Callback scope
//===--------------------------------------------------------------------===//
// trivially destructible, so it needs no exit-time destructor
static thread_local Context *current_context = nullptr;

WriterCallbackScope::WriterCallbackScope(Context &context) : previous(current_context) {
	current_context = &context;
}

WriterCallbackScope::~WriterCallbackScope() {
	current_context = previous;
}

Context *WriterCallbackScope::Current() {
	return current_context;
}

//===--------------------------------------------------------------------===//
// Memory
//===--------------------------------------------------------------------===//
void ReservationAccount::Grow(idx_t bytes) {
	auto context = WriterCallbackScope::Current();
	lock_guard<mutex> guard(lock);
	if (!reservation) {
		if (!context) {
			// outside of a callback there is nothing to reserve through
			return;
		}
		reservation = make_uniq<cxx::MemoryReservation>(context->ReserveMemory(total + bytes));
	} else {
		reservation->Resize(total + bytes);
	}
	total += bytes;
}

void ReservationAccount::Shrink(idx_t bytes) {
	lock_guard<mutex> guard(lock);
	if (!reservation) {
		return;
	}
	total -= MinValue(total, bytes);
	reservation->Resize(total);
}

AllocatedData::AllocatedData(AllocatedData &&other) noexcept {
	*this = std::move(other);
}

AllocatedData &AllocatedData::operator=(AllocatedData &&other) noexcept {
	if (this != &other) {
		Reset();
		pointer = other.pointer;
		size = other.size;
		capacity = other.capacity;
		heap = std::move(other.heap);
		account = std::move(other.account);
		block = std::move(other.block);
		pin = std::move(other.pin);
		other.pointer = nullptr;
		other.size = 0;
		other.capacity = 0;
	}
	return *this;
}

AllocatedData::~AllocatedData() {
	Reset();
}

void AllocatedData::Reset() {
	if (account) {
		account->Shrink(size);
		account.reset();
	}
	heap.reset();
	pin.reset();
	block.reset();
	pointer = nullptr;
	size = 0;
	capacity = 0;
}

AllocatedData Allocator::Allocate(idx_t size) {
	AllocatedData result;
	auto context = WriterCallbackScope::Current();
	if (size >= MANAGED_SIZE_THRESHOLD && context) {
		auto allocation = context->AllocateBuffer(cxx::MemoryTag::EXTENSION, size);
		result.block = make_uniq<cxx::BufferBlock>(std::move(allocation.block));
		result.pin = make_uniq<cxx::BufferPin>(std::move(allocation.pin));
		result.pointer = result.pin->Data();
		result.capacity = result.pin->Size();
	} else {
		// reserved before it is allocated, so a buffer over the limit fails before the memory is used
		account->Grow(size);
		result.account = account;
		result.heap.reset(new uint8_t[MaxValue<idx_t>(size, 1)]);
		result.pointer = result.heap.get();
		result.capacity = size;
	}
	result.size = size;
	return result;
}

//===--------------------------------------------------------------------===//
// Streams
//===--------------------------------------------------------------------===//
MemoryStream::MemoryStream(Allocator &allocator_p, idx_t capacity_p) : allocator(allocator_p) {
	owned = allocator_p.Allocate(capacity_p);
	data = owned.get();
	capacity = owned.GetCapacity();
}

MemoryStream::MemoryStream(data_ptr_t buffer, idx_t capacity_p) : data(buffer), capacity(capacity_p) {
}

MemoryStream::MemoryStream(MemoryStream &&other) noexcept {
	*this = std::move(other);
}

MemoryStream &MemoryStream::operator=(MemoryStream &&other) noexcept {
	if (this != &other) {
		allocator = other.allocator;
		owned = std::move(other.owned);
		data = other.data;
		position = other.position;
		capacity = other.capacity;
		other.data = nullptr;
		other.position = 0;
		other.capacity = 0;
	}
	return *this;
}

void MemoryStream::WriteData(const_data_ptr_t buffer, idx_t write_size) {
	if (position + write_size > capacity) {
		if (!allocator) {
			throw InternalException("Failed to write to a MemoryStream: it is full and does not own its buffer");
		}
		auto new_capacity = MaxValue<idx_t>(capacity, 1);
		while (new_capacity < position + write_size) {
			new_capacity *= 2;
		}
		auto new_owned = allocator->Allocate(new_capacity);
		if (position > 0) {
			std::memcpy(new_owned.get(), data, position);
		}
		owned = std::move(new_owned);
		data = owned.get();
		capacity = owned.GetCapacity();
	}
	if (write_size > 0) {
		std::memcpy(data + position, buffer, write_size);
	}
	position += write_size;
}

//===--------------------------------------------------------------------===//
// Types
//===--------------------------------------------------------------------===//
PhysicalType LogicalType::InternalType() const {
	if (id() != LogicalTypeId::DECIMAL) {
		return PhysicalType::OTHER;
	}
	switch (type->GetDecimalInternalTypeId()) {
	case LogicalTypeId::SMALLINT:
		return PhysicalType::INT16;
	case LogicalTypeId::INTEGER:
		return PhysicalType::INT32;
	case LogicalTypeId::BIGINT:
		return PhysicalType::INT64;
	case LogicalTypeId::HUGEINT:
		return PhysicalType::INT128;
	default:
		// a wide decimal is a BIGNUM blob
		return PhysicalType::VARCHAR;
	}
}

vector<pair<string, LogicalType>> GetNamedChildTypes(Factory &factory, const LogicalType &type_p) {
	auto &type = type_p.Get();
	vector<pair<string, LogicalType>> result;
	switch (type.GetTypeId()) {
	case LogicalTypeId::LIST:
		result.emplace_back("element", LogicalType(type.GetListChildType()));
		break;
	case LogicalTypeId::ARRAY:
		result.emplace_back("element", LogicalType(type.GetArrayChildType()));
		break;
	case LogicalTypeId::MAP:
		result.emplace_back("key", LogicalType(type.GetMapKeyType()));
		result.emplace_back("value", LogicalType(type.GetMapValueType()));
		break;
	case LogicalTypeId::STRUCT:
		// only STRUCT members keep their names, an empty name included
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			result.emplace_back(type.GetStructChildName(i), LogicalType(type.GetStructChildType(i)));
		}
		break;
	case LogicalTypeId::TUPLE:
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			auto name = type.GetStructChildName(i);
			if (name.empty()) {
				name = "element" + std::to_string(i + 1);
			}
			result.emplace_back(std::move(name), LogicalType(type.GetStructChildType(i)));
		}
		break;
	case LogicalTypeId::UNION:
		// the hidden tag in front of the members, named as the engine names an unnamed field
		result.emplace_back("element1", LogicalType(factory.CreateType(LogicalTypeId::UTINYINT)));
		for (idx_t i = 0; i < type.GetUnionMemberCount(); i++) {
			result.emplace_back(type.GetUnionMemberName(i), LogicalType(type.GetUnionMemberType(i)));
		}
		break;
	default:
		throw InternalException("Unsupported type %s in GetNamedChildTypes", type.ToText());
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Column input
//===--------------------------------------------------------------------===//
static const cxx::Vector &ReadableVector(const cxx::Vector &vector) {
	if (vector.GetVectorType() == cxx::VectorType::OTHER) {
		vector.Flatten();
	}
	return vector;
}

ColumnInput::ColumnInput(const cxx::Vector &vector_p, idx_t count_p, const idx_t *rows_p)
    : vector(ReadableVector(vector_p)), view(vector.GetView()), rows(rows_p), count(count_p) {
}

void FlattenNested(const cxx::Vector &vector) {
	if (vector.GetVectorType() != cxx::VectorType::FLAT) {
		vector.Flatten();
	}
}

static bool IsNestedTypeId(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::STRUCT:
	case LogicalTypeId::TUPLE:
	case LogicalTypeId::UNION:
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
		return true;
	default:
		return false;
	}
}

ChildColumnInput::ChildColumnInput(cxx::Vector child, idx_t count, std::vector<idx_t> rows_p, bool has_rows)
    : vector(std::move(child)), rows(std::move(rows_p)) {
	if (IsNestedTypeId(vector.GetLogicalType().GetTypeId())) {
		FlattenNested(vector);
	}
	input = make_uniq<ColumnInput>(vector, count, has_rows ? rows.data() : nullptr);
}

unique_ptr<ChildColumnInput> ChildColumnInput::StructChild(const ColumnInput &input, idx_t child_idx) {
	// the struct is flat: a row of a member is the row of the struct
	std::vector<idx_t> rows;
	const bool has_rows = input.rows || input.view.sel;
	if (has_rows) {
		rows.resize(input.count);
		for (idx_t i = 0; i < input.count; i++) {
			rows[i] = input.Element(i);
		}
	}
	return make_uniq<ChildColumnInput>(input.vector.GetChild(child_idx), input.count, std::move(rows), has_rows);
}

unique_ptr<ChildColumnInput> ChildColumnInput::ListChild(const ColumnInput &input) {
	std::vector<idx_t> rows;
	bool consecutive = true;
	for (idx_t i = 0; i < input.count; i++) {
		if (!input.RowIsValid(i)) {
			continue;
		}
		const auto &entry = input.Value<list_entry_t>(i);
		consecutive = consecutive && entry.offset == rows.size();
		for (idx_t k = 0; k < entry.length; k++) {
			rows.push_back(entry.offset + k);
		}
	}
	const auto count = rows.size();
	return make_uniq<ChildColumnInput>(input.vector.GetChild(0), count, std::move(rows), !consecutive);
}

unique_ptr<ChildColumnInput> ChildColumnInput::ArrayChild(const ColumnInput &input, idx_t array_size) {
	std::vector<idx_t> rows;
	const bool has_rows = input.rows || input.view.sel;
	if (has_rows) {
		rows.reserve(input.count * array_size);
		for (idx_t i = 0; i < input.count; i++) {
			const auto element = input.Element(i);
			for (idx_t k = 0; k < array_size; k++) {
				rows.push_back(element * array_size + k);
			}
		}
	}
	return make_uniq<ChildColumnInput>(input.vector.GetChild(0), input.count * array_size, std::move(rows), has_rows);
}

} // namespace writer
} // namespace parquet_v2
} // namespace duckdb
