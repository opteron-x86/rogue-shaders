#pragma once

#include <d3d11.h>
#include <winrt/base.h>

namespace Util
{
	/**
	 * @brief Signal after a staging copy. Poll before mapping its destination.
	 *
	 * Some drivers can wait on earlier commands even for Map(DO_NOT_WAIT).
	 * An event lets us skip the Map entirely while those commands are in
	 * flight. Keep the nonblocking Map flag as a second guard and as the
	 * fallback when the device cannot create a query.
	 */
	class ReadbackEvent
	{
	public:
		void Create(ID3D11Device* device)
		{
			completed = nullptr;
			const D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
			if (FAILED(device->CreateQuery(&desc, completed.put())))
				completed = nullptr;
		}

		void Signal(ID3D11DeviceContext* context) const
		{
			if (completed)
				context->End(completed.get());
		}

		[[nodiscard]] bool Ready(ID3D11DeviceContext* context) const
		{
			if (!completed)
				return true;
			BOOL done = FALSE;
			return context->GetData(completed.get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK && done;
		}

	private:
		winrt::com_ptr<ID3D11Query> completed;
	};
}
