module;

module UEBabyPramInsightParserMetaDataLayout;

import UEBabyPramInsightParser;
import Potato;
import std;

namespace UEBabyPram::InsightParser
{
	namespace
	{
		// Count and validate the printf conversions of the layout Format. %% is a literal percent and does not consume
		// a metadata value.
		bool CountFormatConversions(std::wstring_view format, std::size_t& count)
		{
			count = 0;
			std::size_t index = 0;
			while (index < format.size())
			{
				if (format[index] != L'%')
				{
					++index;
					continue;
				}

				if (index + 1 >= format.size())
				{
					return false;
				}

				if (format[index + 1] == L'%')
				{
					index += 2;
					continue;
				}

				++index;
				while (index < format.size())
				{
					wchar_t const character = format[index];
					if (
						character == L'-' || character == L'+' || character == L' ' ||
						character == L'#' || character == L'0' || character == L'\''
						)
					{
						++index;
					}
					else
					{
						break;
					}
				}

				while (index < format.size() && format[index] >= L'0' && format[index] <= L'9')
				{
					++index;
				}

				if (index < format.size() && format[index] == L'.')
				{
					++index;
					while (index < format.size() && format[index] >= L'0' && format[index] <= L'9')
					{
						++index;
					}
				}

				while (index < format.size())
				{
					wchar_t const character = format[index];
					if (
						character == L'h' || character == L'l' || character == L'j' ||
						character == L'z' || character == L't' || character == L'L'
						)
					{
						++index;
					}
					else
					{
						break;
					}
				}

				if (index >= format.size())
				{
					return false;
				}

				switch (format[index])
				{
				case L'd':
				case L'i':
				case L'u':
				case L'o':
				case L'x':
				case L'X':
				case L'f':
				case L'F':
				case L'e':
				case L'E':
				case L'g':
				case L'G':
				case L'a':
				case L'A':
				case L'c':
				case L'C':
				case L's':
				case L'S':
				case L'p':
					break;
				default:
					return false;
				}

				++count;
				++index;
			}
			return true;
		}

		struct StringArgument
		{
			std::size_t slot_offset = 0;
			std::size_t offset_from_end = 0;
		};

		// The arguments of one vswprintf call. The argument slots grow from the beginning of the buffer and the
		// string data grows from the end, so a single buffer holds both. When the initial stack buffer is not large
		// enough, a larger block is allocated through the memory resource, the existing slots and strings are copied
		// into it, and the old block is released.
		class MetaDataArgumentBuffer
		{
		public:
			static constexpr std::size_t argument_slot_size = sizeof(std::uintptr_t);
			static constexpr std::size_t allocation_alignment = alignof(std::max_align_t);

			MetaDataArgumentBuffer(
				std::uint8_t* inline_buffer,
				std::size_t inline_capacity,
				std::pmr::memory_resource* resource
			)
				: buffer(inline_buffer)
				, capacity(inline_capacity)
				, string_begin(inline_capacity)
				, resource(resource)
				, string_arguments(resource)
			{
			}

			MetaDataArgumentBuffer(MetaDataArgumentBuffer const&) = delete;
			MetaDataArgumentBuffer& operator=(MetaDataArgumentBuffer const&) = delete;

			~MetaDataArgumentBuffer()
			{
				if (owns_buffer)
				{
					resource->deallocate(buffer, capacity, allocation_alignment);
				}
			}

			bool AppendScalar(void const* data, std::size_t element_len)
			{
				if (data == nullptr || element_len == 0 || element_len > argument_slot_size)
				{
					return false;
				}
				if (!Reserve(argument_slot_size, 0))
				{
					return false;
				}

				std::uint8_t* const slot = buffer + argument_end;
				std::memset(slot, 0, argument_slot_size);
				std::memcpy(slot, data, element_len);
				argument_end += argument_slot_size;
				++argument_count;
				return true;
			}

			bool AppendWideString(std::wstring_view text, std::size_t element_len)
			{
				if (element_len != sizeof(wchar_t))
				{
					return false;
				}
				if (text.size() > (std::numeric_limits<std::size_t>::max() / sizeof(wchar_t)) - 1)
				{
					return false;
				}

				std::size_t const string_size = (text.size() + 1) * sizeof(wchar_t);
				if (!Reserve(argument_slot_size, string_size))
				{
					return false;
				}

				std::size_t const slot_offset = argument_end;
				argument_end += argument_slot_size;

				string_begin -= string_size;
				wchar_t* const target = reinterpret_cast<wchar_t*>(buffer + string_begin);
				if (!text.empty())
				{
					std::memcpy(target, text.data(), text.size() * sizeof(wchar_t));
				}
				target[text.size()] = L'\0';

				string_arguments.push_back(StringArgument{ slot_offset, capacity - string_begin });
				++argument_count;
				return true;
			}

			void Finalize()
			{
				for (StringArgument const& argument : string_arguments)
				{
					wchar_t* const pointer = reinterpret_cast<wchar_t*>(
						buffer + (capacity - argument.offset_from_end)
					);
					std::memcpy(buffer + argument.slot_offset, &pointer, sizeof(pointer));
				}
			}

			std::size_t GetArgumentCount() const { return argument_count; }
			void* GetArguments() const { return buffer; }

		private:
			bool Reserve(std::size_t argument_bytes, std::size_t string_bytes)
			{
				std::size_t const string_used = capacity - string_begin;
				std::size_t const required = argument_end + argument_bytes + string_used + string_bytes;
				return required <= capacity || Grow(required);
			}

			bool Grow(std::size_t required)
			{
				std::size_t new_capacity = capacity;
				while (new_capacity < required)
				{
					if (new_capacity > std::numeric_limits<std::size_t>::max() / 2)
					{
						new_capacity = required;
						break;
					}
					new_capacity *= 2;
				}
				if (new_capacity < required)
				{
					return false;
				}

				void* const allocation = resource->allocate(new_capacity, allocation_alignment);
				std::uint8_t* const new_buffer = static_cast<std::uint8_t*>(allocation);
				std::size_t const string_used = capacity - string_begin;

				if (argument_end != 0)
				{
					std::memcpy(new_buffer, buffer, argument_end);
				}
				if (string_used != 0)
				{
					std::memcpy(
						new_buffer + new_capacity - string_used,
						buffer + string_begin,
						string_used
					);
				}

				if (owns_buffer)
				{
					resource->deallocate(buffer, capacity, allocation_alignment);
				}

				buffer = new_buffer;
				capacity = new_capacity;
				string_begin = new_capacity - string_used;
				owns_buffer = true;
				return true;
			}

			std::uint8_t* buffer = nullptr;
			std::size_t capacity = 0;
			std::size_t argument_end = 0;
			std::size_t string_begin = 0;
			std::size_t argument_count = 0;
			std::pmr::memory_resource* resource = nullptr;
			bool owns_buffer = false;
			std::pmr::vector<StringArgument> string_arguments;
		};

		template<typename ValueT>
		bool AppendScalarValues(
			MetaDataArgumentBuffer& arguments,
			std::span<ValueT const> values,
			std::size_t element_len
		)
		{
			for (ValueT const& value : values)
			{
				if (!arguments.AppendScalar(&value, element_len))
				{
					return false;
				}
			}
			return true;
		}

		std::wstring_view FindLayoutFormat(MetaDataLayout::Layout const& layout, bool& found)
		{
			for (MetaDataLayout::Entry const& entry : layout.entries)
			{
				if (entry.type == MetaDataSpaceType::Format)
				{
					found = true;
					return entry.text;
				}
			}
			found = false;
			return {};
		}
	}

	bool MetaDataLayout::Add(EventID event_id, Wrapper wrapper)
	{
		if (!wrapper)
		{
			return false;
		}

		auto found = layouts.find(event_id);
		bool const is_new = found == layouts.end();
		Layout* layout = nullptr;
		if (is_new)
		{
			event_ids.push_back(event_id);
			layout = &layouts.emplace(event_id, Layout{}).first->second;
		}
		else {
			layout = &found->second;
			layout->entries.clear();
		}

		bool const enumerated = wrapper.Enum([this, layout](std::wstring_view text, MetaDataSpaceType type) {
			layout->entries.push_back(Entry{ type, StoreString(text) });
		});

		if (!enumerated)
		{
			if (is_new)
			{
				layouts.erase(event_id);
				event_ids.pop_back();
			}
			else {
				layout->entries.clear();
			}
			return false;
		}

		return true;
	}

	MetaDataLayout::Layout const* MetaDataLayout::Find(EventID event_id) const
	{
		auto found = layouts.find(event_id);
		return found == layouts.end() ? nullptr : &found->second;
	}

	std::wstring_view MetaDataLayout::StoreString(std::wstring_view text)
	{
		if (text.empty())
		{
			return {};
		}

		std::size_t const required_character_count = text.size();
		if (
			blocks.empty()
			|| blocks.back()->used + required_character_count > blocks.back()->capacity
			)
		{
			// The ordinary block carries 4096 wchar_t characters. A string which is longer than that (which the
			// metadata layouts of the real traces do not carry) gets a dedicated block instead of being split.
			std::size_t const capacity = std::max(block_character_count, required_character_count);
			blocks.push_back(std::make_unique<Block>(capacity));
		}

		Block& block = *blocks.back();
		wchar_t* const target = block.data.get() + block.used;
		std::copy(text.begin(), text.end(), target);
		block.used += required_character_count;
		return std::wstring_view{ target, required_character_count };
	}

	MetaDataLayout::FormatResult MetaDataLayout::TryFormtToString(
		EventID event_id,
		MetaDataWrapper wrapper,
		std::span<wchar_t> out_string,
		std::pmr::memory_resource* resource
	) const
	{
		if (resource == nullptr)
		{
			resource = std::pmr::get_default_resource();
		}

		Layout const* const layout = Find(event_id);
		if (layout == nullptr)
		{
			return { FormatState::NoRequiredEventId, 0 };
		}

		bool found_format = false;
		std::wstring_view const format = FindLayoutFormat(*layout, found_format);
		if (!found_format || format.empty())
		{
			return { FormatState::InvalidFormat, 0 };
		}

		std::size_t conversion_count = 0;
		if (!CountFormatConversions(format, conversion_count))
		{
			return { FormatState::InvalidFormat, 0 };
		}

		alignas(std::max_align_t) std::array<std::uint8_t, 256> stack_buffer{};
		MetaDataArgumentBuffer arguments{ stack_buffer.data(), stack_buffer.size(), resource };
		bool invalid_format = false;

		bool const enumerated = wrapper.ForeachValue(
			[&arguments, &invalid_format](
				std::span<std::uint32_t const>,
				MetaDataValueWrapper,
				MetaDataValueWrapper value
			) -> bool
			{
				bool appended = false;
				switch (value.value_type)
				{
				case MetaDataValueType::Int64:
					appended = AppendScalarValues(arguments, value.AsInt64(), value.element_len);
					break;
				case MetaDataValueType::UInt64:
					appended = AppendScalarValues(arguments, value.AsUInt64(), value.element_len);
					break;
				case MetaDataValueType::Double:
					appended = AppendScalarValues(arguments, value.AsDouble(), value.element_len);
					break;
				case MetaDataValueType::WideString:
				{
					std::span<wchar_t const> const text = value.AsString();
					appended = arguments.AppendWideString(
						std::wstring_view{ text.data(), text.size() },
						value.element_len
					);
					break;
				}
				case MetaDataValueType::ByteString:
				{
					std::span<std::uint8_t const> const bytes = value.AsByteString();
					std::wstring wide;
					if (!bytes.empty())
					{
						Potato::Encode::UnicodeEncoder<char8_t, wchar_t>::EncodeTo(
							std::u8string_view{
								reinterpret_cast<char8_t const*>(bytes.data()),
								bytes.size()
							},
							std::back_inserter(wide)
						);
					}
					appended = arguments.AppendWideString(
						std::wstring_view{ wide },
						static_cast<std::uint32_t>(sizeof(wchar_t))
					);
					break;
				}
				case MetaDataValueType::Bool:
					appended = AppendScalarValues(arguments, value.AsBool(), value.element_len);
					break;
				case MetaDataValueType::None:
				case MetaDataValueType::UnSupport:
				default:
					break;
				}

				if (!appended)
				{
					invalid_format = true;
				}
				return appended;
			}
		);

		if (!enumerated)
		{
			return { invalid_format ? FormatState::InvalidFormat : FormatState::UnknowError, 0 };
		}
		if (invalid_format || arguments.GetArgumentCount() != conversion_count)
		{
			return { FormatState::InvalidFormat, 0 };
		}

		arguments.Finalize();

		std::pmr::wstring format_string{ resource };
		format_string.assign(format.data(), format.size());

		if (out_string.empty())
		{
			return { FormatState::NotEnoughSpace, 0 };
		}

		std::va_list args = reinterpret_cast<std::va_list>(arguments.GetArguments());
		int const written = std::vswprintf(
			out_string.data(),
			out_string.size(),
			format_string.c_str(),
			args
		);
		if (written < 0)
		{
			return { FormatState::NotEnoughSpace, 0 };
		}
		return { FormatState::Done, static_cast<std::size_t>(written) };
	}
}
