#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// Compile the optional pack file once, before publishing any of its entries to Scene Manager.
/// Kept independent of Skyrim so the shipped manifest and failure cases can run in host tests.
namespace WeatherFamilies
{
	using Json = nlohmann::json;
	using Id = std::uint32_t;

	/// Infer the mode for just one source, ignoring the defaults and edits from other layers.
	template <class Entries, class Source, class Period>
	std::optional<bool> InferPeriodMode(const Entries& entries, Source source, Period flat)
	{
		bool found = false;
		for (const auto& entry : entries) {
			if (entry.source != source)
				continue;
			if (entry.period == flat)
				return false;
			found = true;
		}
		return found ? std::optional{ true } : std::nullopt;
	}

	/// Flat seeds can carry a legacy false. Only an explicit pin overrides a periodic v3 timeline.
	template <class Entry>
	bool FamilyPeriodMode(const std::vector<Entry>& entries, std::optional<bool> exactMode, bool periodic, bool v3,
		bool pinned = false)
	{
		if (v3 && periodic)
			return !pinned || exactMode.value_or(true);
		if (exactMode.has_value())
			return *exactMode;
		return InferPeriodMode(entries, decltype(Entry::source)::Overwrite, decltype(Entry::period)::Count).value_or(periodic);
	}

	/// Visit saved entries in increasing priority, expanding flat values only in the resolver's cache.
	template <class Entry, class Path, class Visit>
	void ForEachPeriodEntry(const std::vector<Entry>& entries, bool periodic, const Path* periodicFamilySource, Visit visit)
	{
		using Source = decltype(Entry::source);
		constexpr int count = static_cast<int>(decltype(Entry::period)::Count);
		const auto layer = [&](Source source, bool flat, auto matches) {
			for (const auto& entry : entries) {
				const int slot = static_cast<int>(entry.period);
				if (entry.source == source && slot >= 0 && slot <= count && (slot == count) == flat && matches(entry))
					visit(entry, flat ? 0 : slot, flat ? count : slot + 1);
			}
		};
		const auto all = [](const Entry&) { return true; };
		if (periodic && periodicFamilySource) {
			const auto family = [&](const Entry& entry) { return entry.sourcePath == *periodicFamilySource; };
			const auto exact = std::not_fn(family);
			layer(Source::Overwrite, false, family);
			layer(Source::Overwrite, true, exact);
			layer(Source::Overwrite, false, exact);
		} else {
			layer(Source::Overwrite, !periodic, all);
		}
		layer(Source::User, !periodic, all);
	}

	/// Overlay one saved set on any inherited periods. A tombstone exposes the layer below weather.
	template <class Entry, class Path, class Map, class Key, class Resolve>
	void OverlayPeriodValues(const std::vector<Entry>& entries, bool periodic, const Path* periodicFamilySource,
		Map& values, Key key, Resolve resolve)
	{
		ForEachPeriodEntry(entries, periodic, periodicFamilySource, [&](const Entry& entry, int first, int last) {
			if (entry.paused)
				return;
			if (entry.deleted) {
				if (auto it = values.find(std::invoke(key, entry)); it != values.end())
					for (int slot = first; slot < last; ++slot) {
						it->second[slot].reset();
						it->second.user.reset(slot);
					}
				return;
			}
			const auto& value = std::invoke(resolve, entry);
			if (value.is_null())
				return;
			auto& periods = values[std::invoke(key, entry)];
			for (int slot = first; slot < last; ++slot) {
				periods[slot].emplace(value);
				periods.user.set(slot, entry.source == decltype(Entry::source)::User);
			}
		});
	}

	/// A weather's flags can change its inherited values without changing any saved entry.
	template <class Map>
	class PeriodValueCache
	{
	public:
		/// Rebuild only when the saved entries or the selected exterior profile change.
		template <class Collect>
		const Map& Get(std::uint64_t revision, const Map* fallback, Collect collect)
		{
			if (revision == cachedRevision && fallback == cachedFallback)
				return values;
			if (fallback)
				values = *fallback;
			else
				values.clear();
			collect(values);
			cachedFallback = fallback;
			cachedRevision = revision;
			return values;
		}

	private:
		std::uint64_t cachedRevision = std::numeric_limits<std::uint64_t>::max();
		const Map* cachedFallback = nullptr;
		Map values;
	};

	using Address = std::vector<std::string>;

	enum class FallbackClass : std::uint8_t
	{
		Pleasant = 0,
		Cloudy,
		Rainy,
		Snow,
		Count
	};

	/// Mirrors TESWeather::WeatherDataFlag. Aurora flags alone carry no weather class.
	inline std::optional<FallbackClass> ClassifyWeatherFlags(std::uint8_t flags)
	{
		if (flags & 0x08)
			return FallbackClass::Snow;
		if (flags & 0x04)
			return FallbackClass::Rainy;
		if (flags & 0x02)
			return FallbackClass::Cloudy;
		if (flags & 0x01)
			return FallbackClass::Pleasant;
		return std::nullopt;
	}

	struct AerosolOptics
	{
		std::array<float, 3> scatter{};
		std::array<float, 3> absorption{};
		float phaseG = 0.8f;
	};

	struct AerosolSpec
	{
		std::string type;
		float loading = 1.f;
		float humidity = 50.f;
	};

	using AerosolEvaluator = std::function<AerosolOptics(const AerosolSpec&)>;
	using RegionResolver = std::function<Id(const std::string&)>;

	struct ChannelWindow
	{
		float start = 0.f;
		float end = 1.f;
	};

	struct ChannelSpec
	{
		std::string name;
		ChannelWindow rise;
		ChannelWindow fall;
		std::vector<Address> prefixes;
	};

	enum class ControlKind : std::uint8_t
	{
		Scalar,
		OpacAerosol
	};

	struct ControlSpec
	{
		ControlKind kind = ControlKind::Scalar;
		Address path;
		std::string channel;
	};

	struct ScalarModifier
	{
		float mul = 1.f;
		float add = 0.f;
	};

	struct BiomeSpec
	{
		std::string name;
		std::vector<Id> regions;
		std::map<Address, ScalarModifier> addressMods;
	};

	struct AltitudeMod
	{
		float mulAtTop = 1.f;
		float addAtTop = 0.f;
	};

	struct AltitudeSpec
	{
		bool enabled = false;
		float seaLevel = -14500.f;  // Base for raw world Z. Use zero for sea-level-relative altitude.
		float range = 45000.f;
		float deadband = 250.f;
		std::map<Address, AltitudeMod> addressMods;
	};

	struct Profile
	{
		Json base;
		std::vector<Json> periods;
		bool periodic = false;
	};

	struct Target
	{
		Id weather;
		Id exteriorPeer;  // Nonzero only for a window weather.
	};

	struct Family
	{
		std::string name;
		Profile exterior;
		Profile window;
		std::optional<std::array<float, 3>> windowTransmission;
		std::vector<Target> targets;
		int severity = 0;
	};

	struct Plan
	{
		// Version 1 maps every key to a single group. Version 2 gives each
		// slider a short name and a full catalog address, including the leaf.
		std::string feature;
		std::vector<std::string> path;
		std::map<std::string, std::vector<std::string>> controls;
		std::vector<Family> families;
		std::string inactiveReason;

		// Version 3 keeps authored names in controlSpecs. Each key in controls and
		// compiled profiles represents one scalar, preserving the Documents entry count.
		std::map<std::string, ControlSpec> controlSpecs;
		std::map<std::string, ChannelSpec> channels;
		std::map<Address, std::string> addressChannels;
		std::array<std::string, static_cast<std::size_t>(FallbackClass::Count)> fallbacks;
		std::vector<BiomeSpec> biomes;
		AltitudeSpec altitude;

		std::map<std::string, Json> Documents(const Json& values) const
		{
			std::map<std::string, Json> documents;
			for (const auto& [key, value] : values.items()) {
				const auto& address = controls.empty() ? path : controls.at(key);
				const auto& owner = controls.empty() ? feature : address.front();
				auto& document = documents[owner];
				document["_feature"] = owner;
				auto* setting = &document;
				for (std::size_t i = controls.empty() ? 0 : 1; i < address.size(); ++i)
					setting = &(*setting)[address[i]];
				if (controls.empty())
					(*setting)[key] = value;
				else
					*setting = value;
			}
			return documents;
		}
	};

	/// Exact channel assignments override even a full-length prefix.
	inline std::optional<std::string_view> ResolveChannelForAddress(const Plan& plan, const Address& address)
	{
		if (auto it = plan.addressChannels.find(address); it != plan.addressChannels.end())
			return it->second;

		std::optional<std::string_view> result;
		std::size_t longest = 0;
		for (const auto& [name, channel] : plan.channels) {
			for (const auto& prefix : channel.prefixes) {
				if (prefix.size() > longest && prefix.size() <= address.size() &&
					std::equal(prefix.begin(), prefix.end(), address.begin())) {
					longest = prefix.size();
					result = name;
				}
			}
		}
		return result;
	}

	/// Remap the raw transition before the caller applies easing.
	inline float EvaluateChannelProgress(const ChannelWindow& window, float rawPct)
	{
		if (window.end <= window.start)
			return rawPct >= window.start ? 1.f : 0.f;
		return std::clamp((rawPct - window.start) / (window.end - window.start), 0.f, 1.f);
	}

	/// Severity sets the direction for a whole transition. Ties use the individual scalar.
	inline bool IsRisingTransition(std::optional<int> outgoingSeverity, std::optional<int> incomingSeverity,
		std::optional<float> outgoingValue, std::optional<float> incomingValue)
	{
		if (outgoingSeverity && incomingSeverity && *outgoingSeverity != *incomingSeverity)
			return *incomingSeverity > *outgoingSeverity;
		return !outgoingValue || !incomingValue || *incomingValue >= *outgoingValue;
	}

	/// Keep the last applied altitude until movement reaches the deadband in either direction.
	inline float QuantizeAltitude(float rawAltitude, float lastAppliedAltitude, float deadband, bool hasLast)
	{
		if (!std::isfinite(rawAltitude))
			return hasLast && std::isfinite(lastAppliedAltitude) ? lastAppliedAltitude : 0.f;
		if (!hasLast || !std::isfinite(lastAppliedAltitude) || deadband <= 0.f ||
			std::abs(rawAltitude - lastAppliedAltitude) >= deadband)
			return rawAltitude;
		return lastAppliedAltitude;
	}

	/// Fraction of the climb from the reference altitude to the top of the modifier range.
	inline float ComputeAltitudeFactor(float altitude, float baseAltitude, float range)
	{
		if (range <= 0.f || !std::isfinite(range) || !std::isfinite(altitude) || !std::isfinite(baseAltitude))
			return 0.f;
		return std::clamp((altitude - baseAltitude) / range, 0.f, 1.f);
	}

	/// Apply the scale before the offset.
	inline float ApplyModifier(float base, const ScalarModifier& mod)
	{
		return base * mod.mul + mod.add;
	}

	/// A default-constructed modifier is the identity at either endpoint.
	inline ScalarModifier BlendModifier(const ScalarModifier& from, const ScalarModifier& to, float t)
	{
		return { std::lerp(from.mul, to.mul, t), std::lerp(from.add, to.add, t) };
	}

	inline void Check(bool condition, const std::string& message)
	{
		if (!condition)
			throw std::invalid_argument(message);
	}

	namespace detail
	{
		inline void CheckKeys(const Json& object, std::initializer_list<std::string_view> allowed, const std::string& context)
		{
			Check(object.is_object(), "Expected an object for " + context);
			for (const auto& [key, value] : object.items())
				Check(std::find(allowed.begin(), allowed.end(), key) != allowed.end(), "Unknown " + context + " key " + key);
		}

		inline float ReadFloat(const Json& object, const std::string& key, float fallback,
			double minimum = std::numeric_limits<float>::lowest(), double maximum = std::numeric_limits<float>::max())
		{
			const auto it = object.find(key);
			if (it == object.end())
				return fallback;
			Check(it->is_number(), "Expected a number for " + key);
			const auto value = it->get<double>();
			Check(value >= minimum && value <= maximum, "Invalid numeric value for " + key);
			return static_cast<float>(value);
		}

		inline Address ReadAddress(const Json& parts, const std::string& key, std::size_t minimum)
		{
			Check(parts.is_array() && parts.size() >= minimum && parts.size() <= 18, "Invalid address for " + key);
			Address address;
			for (const auto& part : parts) {
				Check(part.is_string(), "Invalid path for " + key);
				const auto& token = part.get_ref<const std::string&>();
				Check(!token.empty() && token.front() != '_' && token.find('/') == std::string::npos, "Invalid path for " + key);
				address.push_back(token);
			}
			return address;
		}

		inline ChannelWindow ReadWindow(const Json& channel, const std::string& key)
		{
			const auto it = channel.find(key);
			if (it == channel.end())
				return {};
			const auto& bounds = *it;
			Check(bounds.is_array() && bounds.size() == 2 && bounds[0].is_number() && bounds[1].is_number(),
				"Expected [start, end] for " + key);
			const double start = bounds[0].get<double>(), end = bounds[1].get<double>();
			Check(start >= 0 && start <= end && end <= 1, "Invalid channel window for " + key);
			return { static_cast<float>(start), static_cast<float>(end) };
		}

		inline void ReadChannels(const Json& channels, Plan& plan)
		{
			Check(channels.is_object(), "Expected named channels");
			std::set<Address> assigned;
			for (const auto& [name, row] : channels.items()) {
				Check(!name.empty(), "Empty channel name");
				CheckKeys(row, { "rise", "fall", "prefixes" }, "channel " + name);
				auto& channel = plan.channels[name];
				channel.name = name;
				channel.rise = ReadWindow(row, "rise");
				channel.fall = ReadWindow(row, "fall");
				if (auto prefixes = row.find("prefixes"); prefixes != row.end()) {
					Check(prefixes->is_array(), "Expected channel prefixes for " + name);
					for (const auto& prefix : *prefixes) {
						auto address = ReadAddress(prefix, name, 1);
						Check(assigned.insert(address).second, "Duplicate channel prefix in " + name);
						channel.prefixes.push_back(std::move(address));
					}
				}
			}
		}

		// Only one OPAC control can own these addresses. An underscore reserves its
		// internal keys against collisions with every legal authored control name.
		inline const std::array<Address, 7> kOpticsAddresses{ { { "PhysicalSky", "aerosolScatter", "x" },
			{ "PhysicalSky", "aerosolScatter", "y" },
			{ "PhysicalSky", "aerosolScatter", "z" },
			{ "PhysicalSky", "aerosolAbsorption", "x" },
			{ "PhysicalSky", "aerosolAbsorption", "y" },
			{ "PhysicalSky", "aerosolAbsorption", "z" },
			{ "PhysicalSky", "aerosolPhaseG" } } };

		inline std::string OpticsKey(std::size_t index)
		{
			return "_opac" + std::to_string(index);
		}

		inline bool IsAerosolCoefficient(const Address& address)
		{
			return std::find(kOpticsAddresses.begin(), kOpticsAddresses.begin() + 6, address) != kOpticsAddresses.begin() + 6;
		}

		inline void ExpandAerosol(const Json& value, const AerosolEvaluator& evaluateAerosol, Json& values)
		{
			CheckKeys(value, { "type", "loading", "humidity" }, "opacAerosol");
			Check(value.contains("type") && value.at("type").is_string(), "Expected an aerosol type");
			AerosolSpec spec;
			spec.type = value.at("type").get<std::string>();
			if (spec.type == "continental_clean")
				spec.type = "continental";
			if (spec.type == "maritime_clean")
				spec.type = "maritime";
			Check(spec.type == "continental" || spec.type == "maritime" || spec.type == "urban" || spec.type == "desert",
				"Unknown aerosol type " + spec.type);
			spec.loading = ReadFloat(value, "loading", spec.loading, 0, 10);
			spec.humidity = ReadFloat(value, "humidity", spec.humidity, 0, 99);

			const auto optics = evaluateAerosol(spec);
			const std::array coefficients{ optics.scatter[0], optics.scatter[1], optics.scatter[2],
				optics.absorption[0], optics.absorption[1], optics.absorption[2], optics.phaseG };
			for (std::size_t i = 0; i < coefficients.size(); ++i) {
				Check(std::isfinite(coefficients[i]), "Non-finite aerosol coefficient");
				if (i < coefficients.size() - 1)  // Phase G is signed.
					Check(coefficients[i] >= 0.f, "Negative aerosol coefficient");
				values[OpticsKey(i)] = coefficients[i];
			}
		}

		inline void ReadControls(const Json& controls, bool v3, const AerosolEvaluator& evaluateAerosol, Plan& plan)
		{
			Check(controls.is_object() && !controls.empty(), "Expected named weather controls");
			std::set<Address> addresses;
			for (const auto& [key, row] : controls.items()) {
				Check(!key.empty() && key.front() != '_', "Invalid control name " + key);
				ControlSpec spec;
				if (v3 && row.is_object()) {
					CheckKeys(row, { "kind", "path", "channel" }, "control " + key);
					if (row.contains("channel")) {
						Check(row.at("channel").is_string(), "Invalid channel for " + key);
						spec.channel = row.at("channel").get<std::string>();
						Check(spec.channel.empty() || plan.channels.contains(spec.channel), "Unknown channel for " + key);
					}
					if (row.contains("kind")) {
						Check(row.at("kind") == "opacAerosol" && !row.contains("path"), "Invalid control kind or path for " + key);
						Check(static_cast<bool>(evaluateAerosol), "opacAerosol requires an evaluateAerosol callback");
						spec.kind = ControlKind::OpacAerosol;
					} else {
						Check(row.contains("path"), "Expected a path for " + key);
						spec.path = ReadAddress(row.at("path"), key, 2);
					}
				} else {
					spec.path = ReadAddress(row, key, 2);
				}

				const auto add = [&](const std::string& alias, const Address& address) {
					Check(addresses.insert(address).second, "Duplicate address for " + key);
					plan.controls.emplace(alias, address);
					if (!spec.channel.empty())
						plan.addressChannels.emplace(address, spec.channel);
				};
				if (spec.kind == ControlKind::OpacAerosol) {
					for (std::size_t i = 0; i < kOpticsAddresses.size(); ++i)
						add(OpticsKey(i), kOpticsAddresses[i]);
				} else {
					add(key, spec.path);
				}
				if (v3)
					plan.controlSpecs.emplace(key, std::move(spec));
			}
			// A scalar cannot be a parent. Sorted addresses put each prefix next to its first child.
			const Address* previous = nullptr;
			for (const auto& address : addresses) {
				Check(!previous || previous->size() >= address.size() ||
						  !std::equal(previous->begin(), previous->end(), address.begin()),
					"Overlapping weather controls");
				previous = &address;
			}
		}

		template <class Mod>
		void ReadModifiers(const Json& mods, const Plan& plan, std::map<Address, Mod>& result,
			const std::string& mulKey, const std::string& addKey)
		{
			Check(mods.is_object(), "Expected a modifier object");
			for (const auto& [key, row] : mods.items()) {
				const auto control = plan.controlSpecs.find(key);
				Check(control != plan.controlSpecs.end(), "Unknown modifier control " + key);
				CheckKeys(row, { mulKey, addKey }, "modifier " + key);
				const float mul = ReadFloat(row, mulKey, 1.f);
				const float add = ReadFloat(row, addKey, 0.f);
				if (control->second.kind == ControlKind::Scalar) {
					result.emplace(control->second.path, Mod{ mul, add });
				} else {
					Check(mul >= 0.f, "Negative opacAerosol " + mulKey);
					Check(!row.contains(addKey) || row.at(addKey) == 0, "opacAerosol does not support " + addKey);
					// Particle loading scales both RGB triplets. Phase G stays unchanged.
					for (const auto& address : kOpticsAddresses)
						if (address.back() != "aerosolPhaseG")
							result.emplace(address, Mod{ mul, 0.f });
				}
			}
		}

		inline void ReadBiomes(const Json& biomes, const RegionResolver& resolveRegion, Plan& plan)
		{
			Check(biomes.is_object(), "Expected named biomes");
			std::set<Id> assigned;
			for (const auto& [name, row] : biomes.items()) {
				Check(static_cast<bool>(resolveRegion), "Biomes require a resolveRegion callback");
				CheckKeys(row, { "regions", "mods" }, "biome " + name);
				Check(!name.empty() && row.contains("regions") && row.at("regions").is_array() && row.contains("mods"),
					"Expected regions and mods for biome " + name);
				BiomeSpec biome;
				biome.name = name;
				for (const auto& region : row.at("regions")) {
					Check(region.is_string() && region != "", "Invalid region in " + name);
					const auto& key = region.get_ref<const std::string&>();
					if (const Id id = resolveRegion(key)) {
						Check(assigned.insert(id).second, "Duplicate biome region " + key);
						biome.regions.push_back(id);
					}
				}
				ReadModifiers(row.at("mods"), plan, biome.addressMods, "mul", "add");
				if (!biome.regions.empty())
					plan.biomes.push_back(std::move(biome));
			}
		}

		inline void ReadAltitude(const Json& row, Plan& plan)
		{
			CheckKeys(row, { "seaLevel", "range", "deadband", "mods" }, "altitude");
			auto& altitude = plan.altitude;
			altitude.seaLevel = ReadFloat(row, "seaLevel", altitude.seaLevel);
			altitude.range = ReadFloat(row, "range", altitude.range);
			altitude.deadband = ReadFloat(row, "deadband", altitude.deadband, 0);
			Check(altitude.range > 0.f, "Expected a positive altitude range");
			Check(row.contains("mods"), "Expected altitude mods");
			ReadModifiers(row.at("mods"), plan, altitude.addressMods, "mulAtTop", "addAtTop");
			altitude.enabled = true;
		}

		inline void ReadFallbacks(const Json& fallbacks, const Json& groups, Plan& plan)
		{
			constexpr std::array classes{ "pleasant", "cloudy", "rainy", "snow" };
			Check(fallbacks.is_object(), "Expected weather fallbacks");
			for (const auto& [key, value] : fallbacks.items()) {
				// Accept the editor's flag labels (Rainy) and lowercase manifest keys (rainy).
				auto flag = key;
				if (!flag.empty() && flag.front() >= 'A' && flag.front() <= 'Z')
					flag.front() += 'a' - 'A';
				const auto it = std::find(classes.begin(), classes.end(), flag);
				Check(it != classes.end(), "Unknown fallback class " + key);
				Check(value.is_string() && groups.contains(value.get_ref<const std::string&>()), "Unknown fallback family for " + key);
				auto& family = plan.fallbacks[it - classes.begin()];
				Check(family.empty(), "Duplicate fallback class " + key);
				family = value.get<std::string>();
			}
		}
	}

	template <class PeriodNames>
	Profile ReadProfile(const Json& data, const PeriodNames& names, const Plan& plan, const AerosolEvaluator& evaluateAerosol = {})
	{
		Check(data.is_object() && data.contains("base"), "Expected a base setting group");
		const auto apply = [&](Json& values, const Json& settings, const std::string& period) {
			Check(settings.is_object() && !settings.empty(), "Expected settings for " + period);
			for (const auto& [key, value] : settings.items()) {
				const auto spec = plan.controlSpecs.find(key);
				Check(!key.empty() && key.front() != '_', "Invalid control name " + key);
				Check(plan.controls.empty() || spec != plan.controlSpecs.end() || plan.controls.contains(key), "Unknown weather control " + key);
				Check(plan.controls.empty() || data.at("base").contains(key), "Missing base value for " + key);
				if (spec != plan.controlSpecs.end() && spec->second.kind == ControlKind::OpacAerosol) {
					detail::ExpandAerosol(value, evaluateAerosol, values);
				} else {
					Check(value.is_number() && std::isfinite(value.get<float>()), "Expected a finite numeric value for " + key);
					values[key] = value;
				}
			}
		};

		Profile result;
		apply(result.base, data.at("base"), "base");
		result.periodic = data.size() > 1;
		if (result.periodic) {
			result.periods.assign(std::distance(names.begin(), names.end()), result.base);
			for (const auto& [period, settings] : data.items()) {
				if (period == "base")
					continue;
				const auto it = std::find(names.begin(), names.end(), period);
				Check(it != names.end(), "Unknown period " + period);
				apply(result.periods[std::distance(names.begin(), it)], settings, period);
			}
		}
		return result;
	}

	/// A missing optional window plugin resolves to zero. Never infer an ID from a name or a flag.
	template <class PeriodNames, class IsLoaded, class ResolveWeather>
	Plan Compile(const Json& data, const PeriodNames& names, IsLoaded isLoaded, ResolveWeather resolveWeather,
		const RegionResolver& resolveRegion, const AerosolEvaluator& evaluateAerosol)
	{
		const auto& version = data.at("version");
		Check(version.is_number_integer() && (version == 1 || version == 2 || version == 3), "Unsupported weather family version");
		const bool v3 = version == 3;
		Plan plan;
		for (const auto& [key, value] : data.items())
			Check(key == "version" || key == "requires" || key == "excludes" || key == "families" ||
					  (version == 1 ? key == "feature" || key == "path" : key == "controls") ||
					  (v3 && (key == "channels" || key == "fallbacks" || key == "biomes" || key == "altitude")),
				"Unknown manifest key " + key);
		for (const std::string key : { "requires", "excludes" }) {
			if (!data.contains(key))
				continue;
			Check(data.at(key).is_array(), "Expected a plugin array for " + key);
			for (const auto& plugin : data.at(key)) {
				const auto name = plugin.get<std::string>();
				Check(!name.empty(), "Empty plugin name");
				if (isLoaded(name) != (key == "requires")) {
					plan.inactiveReason = key + " " + name;
					return plan;
				}
			}
		}
		if (version == 1) {
			plan.feature = data.at("feature").get<std::string>();
			plan.path = data.at("path").get<std::vector<std::string>>();
			Check(!plan.feature.empty() && plan.path.size() <= 16, "Invalid setting address");
			for (const auto& component : plan.path)
				Check(!component.empty() && component.front() != '_', "Invalid setting path");
		} else {
			if (data.contains("channels"))
				detail::ReadChannels(data.at("channels"), plan);
			detail::ReadControls(data.at("controls"), v3, evaluateAerosol, plan);
		}
		const auto& groups = data.at("families");
		Check(groups.is_object() && !groups.empty(), "Expected weather families");
		if (data.contains("fallbacks"))
			detail::ReadFallbacks(data.at("fallbacks"), groups, plan);
		if (data.contains("biomes"))
			detail::ReadBiomes(data.at("biomes"), resolveRegion, plan);
		if (data.contains("altitude"))
			detail::ReadAltitude(data.at("altitude"), plan);

		std::set<Id> assigned;
		for (const auto& [name, group] : groups.items()) {
			Check(!name.empty() && group.is_object(), "Invalid weather family");
			for (const auto& [key, value] : group.items())
				Check(key == "forms" || key == "exterior" || key == "window" ||
						  (version != 1 && key == "windowTransmission") || (v3 && key == "severity"),
					"Unknown family key " + key);
			Family family;
			family.name = name;
			if (auto severity = group.find("severity"); severity != group.end()) {
				Check(severity->is_number_integer() && severity->get<double>() >= std::numeric_limits<int>::min() &&
						  severity->get<double>() <= std::numeric_limits<int>::max(),
					"Invalid severity in " + name);
				family.severity = severity->get<int>();
			}
			if (auto transmission = group.find("windowTransmission"); transmission != group.end()) {
				Check(transmission->is_array() && transmission->size() == 3, "Expected an RGB triplet in " + name);
				for (const auto& c : *transmission)
					Check(c.is_number() && c >= 0.f && c <= 2.f, "Invalid window transmission in " + name);
				family.windowTransmission = transmission->get<std::array<float, 3>>();
			}
			family.exterior = ReadProfile(group.at("exterior"), names, plan, evaluateAerosol);
			if (group.contains("window"))
				family.window = ReadProfile(group.at("window"), names, plan, evaluateAerosol);
			const bool isFallback = std::find(plan.fallbacks.begin(), plan.fallbacks.end(), name) != plan.fallbacks.end();
			const auto& forms = group.at("forms");
			Check(forms.is_object() && (!forms.empty() || isFallback), "Expected weather forms in " + name);
			for (const auto& [key, peer] : forms.items()) {
				const Id exterior = resolveWeather(key);
				if (exterior) {
					Check(assigned.insert(exterior).second, "Duplicate weather " + key);
					family.targets.push_back({ exterior, 0 });
				}
				if (peer.is_null())
					continue;
				Check(group.contains("window") && peer.is_string(), "Expected a window profile and form for " + key);
				const auto windowKey = peer.get<std::string>();
				const Id window = resolveWeather(windowKey);
				if (exterior && window) {
					Check(assigned.insert(window).second, "Duplicate weather " + windowKey);
					family.targets.push_back({ window, exterior });
				}
			}
			// Fallback profiles remain usable even if all their explicit forms are absent.
			if (!family.targets.empty() || isFallback)
				plan.families.push_back(std::move(family));
		}
		return plan;
	}

	/// Compile legacy packs and scalar-only v3 packs without region or OPAC dependencies.
	template <class PeriodNames, class IsLoaded, class ResolveWeather>
	Plan Compile(const Json& data, const PeriodNames& names, IsLoaded isLoaded, ResolveWeather resolveWeather)
	{
		return Compile(data, names, std::ref(isLoaded), std::ref(resolveWeather), {}, {});
	}
}
