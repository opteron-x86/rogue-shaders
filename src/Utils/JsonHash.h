#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <type_traits>

namespace Util
{
	// Incremental FNV-1a for dirty checks. Keep encoding in sync with PhysicalSky's CloudHash.
	struct JsonHash
	{
		std::uint64_t value = 14695981039346656037ULL;

		void Byte(std::uint8_t byte)
		{
			value = (value ^ byte) * 1099511628211ULL;
		}

		template <class T>
			requires(std::is_integral_v<T> || std::is_enum_v<T>)
		void Add(T v)
		{
			auto bits = static_cast<std::uint64_t>(v);
			for (std::size_t i = 0; i < sizeof(T); ++i) {
				Byte(static_cast<std::uint8_t>(bits));
				bits >>= 8;
			}
		}

		// Normalize signed zero and NaN payloads even under fast floating-point modes.
		void Add(float v)
		{
			const auto bits = std::bit_cast<std::uint32_t>(v);
			const auto magnitude = bits & 0x7fffffffU;
			const auto normalized = magnitude == 0 ? 0U : bits;
			Add(magnitude > 0x7f800000U ? 0x7fc00000U : normalized);
		}

		void Add(double v)
		{
			const auto bits = std::bit_cast<std::uint64_t>(v);
			const auto magnitude = bits & 0x7fffffffffffffffULL;
			const auto normalized = magnitude == 0 ? 0ULL : bits;
			Add(magnitude > 0x7ff0000000000000ULL ? 0x7ff8000000000000ULL : normalized);
		}

		void Add(std::string_view text)
		{
			Add(text.size());
			for (char byte : text)
				Byte(static_cast<std::uint8_t>(byte));
		}

		// SceneBlend already owns JSON. Walk it in place, including unknown endpoint fields.
		void AddJson(const nlohmann::json& node)
		{
			using Type = nlohmann::json::value_t;
			Add(node.type());
			switch (node.type()) {
			case Type::object:
			case Type::array:
				Add(node.size());
				for (auto it = node.begin(); it != node.end(); ++it) {
					if (node.is_object())
						Add(it.key());
					AddJson(*it);
				}
				break;
			case Type::string:
				Add(node.get_ref<const std::string&>());
				break;
			case Type::binary:
				{
					const auto& bin = node.get_ref<const nlohmann::json::binary_t&>();
					Add(bin.has_subtype());
					if (bin.has_subtype())
						Add(bin.subtype());
					Add(bin.size());
					for (auto byte : bin)
						Byte(byte);
					break;
				}
			case Type::boolean:
				Add(node.get<bool>());
				break;
			case Type::number_integer:
				Add(node.get<std::int64_t>());
				break;
			case Type::number_unsigned:
				Add(node.get<std::uint64_t>());
				break;
			case Type::number_float:
				Add(node.get<double>());
				break;
			case Type::null:
			case Type::discarded:
				break;
			}
		}
	};
}
