// ============================================================================
// Dynamic LOD — GPU Multi-Draw Compaction Pass 2 (Expand 64-Triangle Chunks)
// ----------------------------------------------------------------------------
// Dispatched via DispatchIndirect from CompactMeshTasks.cs.hlsl. Each 64-thread
// group expands one CompactWorkTask into up to 64 contiguous CompactedMeshChunk
// records with pre-resolved instance indices for single-draw vertex pulling.
// ============================================================================

static const uint kMeshChunkIndices = 192u;  // 64 triangles * 3 indices

// Byte-for-byte match with `streamlod::adapter::CompactMeshCandidate` (32 bytes).
struct CompactMeshCandidate
{
	uint bucketIndex;
	uint instanceOffset;
	uint instanceCapacity;
	uint baseVertex;

	uint startIndex;
	uint indexCount;
	uint groupIndex;
	uint payloadId;
};

// Byte-for-byte match with `streamlod::adapter::CompactWorkTask` (16 bytes).
struct CompactWorkTask
{
	uint candIdx;
	uint firstChunk;
	uint chunkCount;
	uint dstBase;
};

// Byte-for-byte match with `streamlod::adapter::CompactedMeshChunk` (16 bytes).
struct CompactedMeshChunk
{
	uint baseVertex;       // Vertex base offset inside Mega-VB slab
	uint realInstIdx;      // Resolved instance index into Instances[]
	uint startIndex;       // Start index inside Mega-IB slab for this 64-tri chunk
	uint indexCountAndId;  // low 16 = chunkIndexCount (3..192), high 16 = payloadId (0..65535)
};

cbuffer CompactExpandParams : register(b0)
{
	uint MaxTasks;
	uint3 Pad;
};

StructuredBuffer<CompactMeshCandidate> Candidates : register(t0);
StructuredBuffer<CompactWorkTask> WorkTasks : register(t1);
StructuredBuffer<uint> VisibleIndices : register(t2);

RWStructuredBuffer<CompactedMeshChunk> CompactedChunks : register(u0);

[numthreads(64, 1, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	const uint taskIdx = gid.x;
	if (taskIdx >= MaxTasks) {
		return;
	}

	const CompactWorkTask task = WorkTasks[taskIdx];
	const uint localIdx = gtid.x;
	if (localIdx >= task.chunkCount) {
		return;
	}

	const CompactMeshCandidate cand = Candidates[task.candIdx];
	const uint chunksPerInst = max((cand.indexCount + (kMeshChunkIndices - 1u)) / kMeshChunkIndices, 1u);
	const uint chunkLinear = task.firstChunk + localIdx;
	const uint instLocal = chunkLinear / chunksPerInst;
	const uint meshletLocal = chunkLinear - instLocal * chunksPerInst;

	const uint realInstIdx = VisibleIndices[cand.instanceOffset + instLocal];
	const uint chunkStart = cand.startIndex + meshletLocal * kMeshChunkIndices;
	const uint chunkIndexCount = min(kMeshChunkIndices, cand.indexCount - meshletLocal * kMeshChunkIndices);

	CompactedMeshChunk outChunk;
	outChunk.baseVertex = cand.baseVertex;
	outChunk.realInstIdx = realInstIdx;
	outChunk.startIndex = chunkStart;
	outChunk.indexCountAndId = (chunkIndexCount & 0xFFFFu) | ((cand.payloadId & 0xFFFFu) << 16u);
	CompactedChunks[task.dstBase + localIdx] = outChunk;
}
