// ============================================================================
// Dynamic LOD — GPU Multi-Draw Compaction Pass 1 (Build 64-Chunk Work Tasks)
// ----------------------------------------------------------------------------
// Reads per-bucket live visible instance counts from CullStatics / CullInstances
// and expands each non-empty (submesh, tier) candidate into contiguous 64-chunk
// work tasks (each chunk = 64 triangles = 192 indices) partitioned per draw group
// (e.g. geometry slab or Texture2DArray material bucket), emitting DispatchIndirect
// args for CompactMeshChunks.cs.hlsl and DrawInstancedIndirect args per group.
// ============================================================================

static const uint kMeshChunkIndices = 192u;  // 64 triangles * 3 indices
static const uint kTaskChunkSpan = 64u;      // 1 threadgroup of 64 threads per task

// Byte-for-byte match with `streamlod::adapter::CompactMeshCandidate` (32 bytes).
struct CompactMeshCandidate
{
	uint bucketIndex;       // Counter slot in ModelCounts (4 bytes/entry)
	uint instanceOffset;    // Start offset in VisibleIndices
	uint instanceCapacity;  // Max visible instances reserved for this bucket
	uint baseVertex;        // Vertex base offset inside Mega-VB slab

	uint startIndex;  // Start index inside Mega-IB slab
	uint indexCount;  // Total indices for this submesh/tier (multiple of 3)
	uint groupIndex;  // Target draw group index (0 .. GroupCount - 1)
	uint payloadId;   // Optional per-candidate ID (e.g. BatchedStaticMaterial index, 0..65535)
};

// Byte-for-byte match with `streamlod::adapter::CompactGroupRange` (16 bytes).
struct CompactGroupRange
{
	uint dstOffset;    // Start slot in CompactedChunks for this draw group
	uint dstCapacity;  // Max chunks reserved for this draw group
	uint pad0;
	uint pad1;
};

// Byte-for-byte match with `streamlod::adapter::CompactWorkTask` (16 bytes).
struct CompactWorkTask
{
	uint candIdx;     // Index into Candidates[]
	uint firstChunk;  // Starting linear chunk index within [0, visCount * chunksPerInst)
	uint chunkCount;  // Number of chunks expanded by this task (1..64)
	uint dstBase;     // Destination start offset in CompactedChunks[]
};

cbuffer CompactTaskParams : register(b0)
{
	uint CandidateCount;
	uint GroupCount;
	uint MaxTasks;
	uint Pad;
};

StructuredBuffer<CompactMeshCandidate> Candidates : register(t0);
ByteAddressBuffer ModelCounts : register(t1);
StructuredBuffer<CompactGroupRange> GroupRanges : register(t2);

RWStructuredBuffer<CompactWorkTask> WorkTasks : register(u0);
RWByteAddressBuffer DispatchArgs : register(u1);        // { taskCount, 1, 1 } (12 bytes)
RWByteAddressBuffer GroupScratchCounts : register(u2);  // GroupCount * 4 bytes (cleared to 0)
RWByteAddressBuffer GroupDrawArgs : register(u3);       // GroupCount * 16 bytes ({ 192, chunkCount, 0, 0 })

[numthreads(64, 1, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	const uint c = tid.x;
	if (c >= CandidateCount) {
		return;
	}

	const CompactMeshCandidate cand = Candidates[c];
	if (cand.groupIndex >= GroupCount || cand.indexCount == 0u || cand.instanceCapacity == 0u) {
		return;
	}

	const uint rawCount = ModelCounts.Load(cand.bucketIndex * 4u);
	const uint visCount = min(rawCount, cand.instanceCapacity);
	if (visCount == 0u) {
		return;
	}

	const uint chunksPerInst = (cand.indexCount + (kMeshChunkIndices - 1u)) / kMeshChunkIndices;
	const uint totalChunks = visCount * chunksPerInst;
	if (totalChunks == 0u) {
		return;
	}

	const CompactGroupRange range = GroupRanges[cand.groupIndex];
	if (range.dstCapacity == 0u) {
		return;
	}

	uint localDstBase = 0u;
	GroupScratchCounts.InterlockedAdd(cand.groupIndex * 4u, totalChunks, localDstBase);
	if (localDstBase >= range.dstCapacity) {
		return;
	}

	const uint clampedChunks = min(totalChunks, range.dstCapacity - localDstBase);
	const uint numTasks = (clampedChunks + (kTaskChunkSpan - 1u)) / kTaskChunkSpan;

	uint taskBase = 0u;
	DispatchArgs.InterlockedAdd(0u, numTasks, taskBase);
	if (taskBase >= MaxTasks) {
		return;
	}

	const uint emitTasks = min(numTasks, MaxTasks - taskBase);
	const uint emittedChunks = min(clampedChunks, emitTasks * kTaskChunkSpan);

	for (uint t = 0u; t < emitTasks; ++t) {
		const uint firstChunk = t * kTaskChunkSpan;
		const uint chunkCnt = min(kTaskChunkSpan, emittedChunks - firstChunk);
		CompactWorkTask task;
		task.candIdx = c;
		task.firstChunk = firstChunk;
		task.chunkCount = chunkCnt;
		task.dstBase = range.dstOffset + localDstBase + firstChunk;
		WorkTasks[taskBase + t] = task;
	}

	GroupDrawArgs.InterlockedMax(cand.groupIndex * 16u + 4u, localDstBase + emittedChunks);
}
