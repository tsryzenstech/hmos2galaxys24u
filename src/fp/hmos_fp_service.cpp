/*
 * HarmonyOS FingerprintAuth HDI service (libfingerprint_auth_interface_service_2.0.z.so).
 */

#include <hdf_base.h>
#include <hdf_log.h>
#include <vector>

#include "v2_0/ifingerprint_auth_interface.h"
#include "hmos_fp_executor.h"

namespace OHOS {
namespace HDI {
namespace FingerprintAuth {
namespace V2_0 {

class HmosFpInterfaceService : public IFingerprintAuthInterface {
public:
	HmosFpInterfaceService()
	{
		sptr<IAllInOneExecutor> exec(new (std::nothrow) HmosFpExecutor());
		if (exec != nullptr)
			executors_.push_back(exec);
	}
	~HmosFpInterfaceService() override = default;

	int32_t GetExecutorList(std::vector<sptr<IAllInOneExecutor>> &allInOneExecutors) override
	{
		allInOneExecutors = executors_;
		return HDF_SUCCESS;
	}

private:
	std::vector<sptr<IAllInOneExecutor>> executors_;
};

extern "C" IFingerprintAuthInterface *FingerprintAuthInterfaceImplGetInstance(void)
{
	return new (std::nothrow) HmosFpInterfaceService();
}

} // namespace V2_0
} // namespace FingerprintAuth
} // namespace HDI
} // namespace OHOS
