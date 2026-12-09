#include "Menu/MenuLinks.h"

#include "I18n/I18n.h"

namespace MenuLinks
{
	const char* GetUrl(Link link)
	{
		switch (link) {
		case Link::GitHub:
			return "https://github.com/opteron-x86/rogue-shaders";
		}
		return "";
	}

	const char* GetLabel(Link link)
	{
		switch (link) {
		case Link::GitHub:
			return T("menu.home.github", "GitHub");
		}
		return "";
	}

	void Open(Link link)
	{
		if (const char* url = GetUrl(link); url && *url)
			ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
	}
}
