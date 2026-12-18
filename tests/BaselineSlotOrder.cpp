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
		if (id == "Cool")
			return " Look\t";
		if (id == "Warm")
			return "look";
		if (id.starts_with("Tier "))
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
		EnableBaselineWithSlot(ids, "Scene A", SlotOf);
		assert(ids == Ids({ "Textures", "Scene A" }));
		EnableBaselineWithSlot(ids, "Textures", SlotOf);
		assert(ids == Ids({ "Scene A", "Textures" }));

		EnableBaselineWithSlot(ids, "Warm", SlotOf);
		EnableBaselineWithSlot(ids, "Ambient", SlotOf);
		EnableBaselineWithSlot(ids, "Cool", SlotOf);
		const Ids expected{ "Scene A", "Textures", "Ambient", "Cool" };
		assert(ids == expected);
		EnableBaselineWithSlot(ids, ids.back(), SlotOf);
		assert(ids == expected);
	}

	void TestSwitchCS()
	{
		Ids ids{ "Scene A", "Cool" };
		// ApplyPack removes the replaced CS payload before enabling the new one.
		std::erase(ids, "Scene A");
		EnableBaselineWithSlot(ids, "Scene B", SlotOf);
		assert(ids == Ids({ "Scene B", "Cool" }));
		std::erase(ids, "Cool");
		assert(ids == Ids({ "Scene B" }));
	}

	void TestSavedOrder()
	{
		Ids ids{ "Warm", "Missing", "Cool", "Textures", "Ambient", "Warm", "Scene B" };
		NormalizeBaselineSlotOrder(ids, SlotOf);
		const Ids expected{ "Missing", "Textures", "Scene B", "Ambient", "Warm" };
		assert(ids == expected);
		NormalizeBaselineSlotOrder(ids, SlotOf);
		assert(ids == expected);

		// FindPack matches ids exactly. A differently cased, unknown id has no slot.
		EnableBaselineWithSlot(ids, "warm", SlotOf);
		assert(ids == Ids({ "Missing", "Textures", "Scene B", "warm", "Ambient", "Warm" }));
		assert(NormalizeSlot("  LoOK\n") == "look");
		assert(NormalizeSlot("\t \v\f").empty());
	}

	void TestLookAndQuality()
	{
		Ids ids{ "Scene B", "Warm", "Tier Performance" };
		EnableBaselineWithSlot(ids, "Cool", SlotOf);
		assert(ids == Ids({ "Scene B", "Tier Performance", "Cool" }));
		EnableBaselineWithSlot(ids, "Tier Balanced", SlotOf);
		assert(ids == Ids({ "Scene B", "Cool", "Tier Balanced" }));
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
