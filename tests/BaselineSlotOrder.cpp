// Standalone C++20 host test. Include src.
#include "Presets/BaselineSlotOrder.h"

#include <cassert>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	using namespace BaselineSlotOrder;
	using Ids = std::vector<std::string>;

	std::string_view SlotOf(std::string_view id)
	{
		if (id == "Rogue Look - Nordic")
			return " Look\t";
		if (id == "Warm")
			return "look";
		if (id.starts_with("Rogue Quality - "))
			return "quality";
		if (id == "Ambient")
			return "audio";
		if (id == "Textures")
			return " \r\n";
		return {};
	}

	void TestStackAndSwap()
	{
		Ids ids;
		EnableBaselineWithSlot(ids, "Textures", SlotOf);
		EnableBaselineWithSlot(ids, "Rogue Native", SlotOf);
		assert(ids == Ids({ "Textures", "Rogue Native" }));
		EnableBaselineWithSlot(ids, "Textures", SlotOf);
		assert(ids == Ids({ "Rogue Native", "Textures" }));

		EnableBaselineWithSlot(ids, "Warm", SlotOf);
		EnableBaselineWithSlot(ids, "Ambient", SlotOf);
		EnableBaselineWithSlot(ids, "Rogue Look - Nordic", SlotOf);
		const Ids expected{ "Rogue Native", "Textures", "Ambient", "Rogue Look - Nordic" };
		assert(ids == expected);
		EnableBaselineWithSlot(ids, ids.back(), SlotOf);
		assert(ids == expected);
	}

	void TestSwitchCS()
	{
		Ids ids{ "Rogue Native", "Rogue Look - Nordic" };
		// ApplyPack removes the replaced CS payload before enabling the new one.
		std::erase(ids, "Rogue Native");
		EnableBaselineWithSlot(ids, "Rogue Weather", SlotOf);
		assert(ids == Ids({ "Rogue Weather", "Rogue Look - Nordic" }));
		std::erase(ids, "Rogue Look - Nordic");
		assert(ids == Ids({ "Rogue Weather" }));
	}

	void TestSavedOrder()
	{
		Ids ids{ "Warm", "Missing", "Rogue Look - Nordic", "Textures", "Ambient", "Warm", "Rogue Weather" };
		NormalizeBaselineSlotOrder(ids, SlotOf);
		const Ids expected{ "Missing", "Textures", "Rogue Weather", "Ambient", "Warm" };
		assert(ids == expected);
		NormalizeBaselineSlotOrder(ids, SlotOf);
		assert(ids == expected);

		// FindPack matches ids exactly. A differently cased, unknown id has no slot.
		EnableBaselineWithSlot(ids, "warm", SlotOf);
		assert(ids == Ids({ "Missing", "Textures", "Rogue Weather", "warm", "Ambient", "Warm" }));
		assert(NormalizeSlot("  LoOK\n") == "look");
		assert(NormalizeSlot("\t \v\f").empty());
	}

	void TestLookAndQuality()
	{
		Ids ids{ "Rogue Weather", "Warm", "Rogue Quality - Performance" };
		EnableBaselineWithSlot(ids, "Rogue Look - Nordic", SlotOf);
		assert(ids == Ids({ "Rogue Weather", "Rogue Quality - Performance", "Rogue Look - Nordic" }));
		EnableBaselineWithSlot(ids, "Rogue Quality - Balanced", SlotOf);
		assert(ids == Ids({ "Rogue Weather", "Rogue Look - Nordic", "Rogue Quality - Balanced" }));
	}
}

int main()
{
	TestStackAndSwap();
	TestSwitchCS();
	TestSavedOrder();
	TestLookAndQuality();
	std::cout << "PASS: Baseline slots, CS switches and saved layer order\n";
}
