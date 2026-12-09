#pragma once

#include <array>

/** @brief The project's external links, shared by the Home page and the help popover. */
namespace MenuLinks
{
	enum class Link
	{
		GitHub
	};

	/** @brief Every active project link, in the order the Home strip and help popover list them. */
	inline constexpr std::array kAll = { Link::GitHub };

	/** @brief The link's URL. */
	const char* GetUrl(Link link);

	/** @brief The link's translated label. */
	const char* GetLabel(Link link);

	/** @brief Opens the link in the default browser. */
	void Open(Link link);
}
