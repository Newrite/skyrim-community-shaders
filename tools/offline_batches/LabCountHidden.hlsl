#include "LabCulling.hlsl"

// Each leaf is present exactly once. A missing increment leaves the original
// draw enabled. A single visible leaf also keeps its entire packet alive.
[numthreads(64, 1, 1)]
void CountHidden(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= InstanceCount || !MipCount)
		return;
	Instance instance = InstanceData[id.x];
	if (instance.group < GroupCount && !Visible(instance.bounds, true))
		InterlockedAdd(GroupResults[instance.group], 1u);
}
