#include "PacketCount.h"

bool PacketCount::allowCounting = true;
std::unordered_map<int_t, long_t> PacketCount::packetCountForID;
std::unordered_map<int_t, long_t> PacketCount::sizeCountForID;
#if defined(PSP_PLATFORM) || defined(PS2_PLATFORM)
PlatformMutex PacketCount::lock;
#define PC_LOCK_GUARD() std::lock_guard<PlatformMutex> guard(lock)
#else
std::mutex PacketCount::lock;
#define PC_LOCK_GUARD() std::lock_guard<std::mutex> guard(lock)
#endif

void PacketCount::countPacket(int_t packetId, long_t size)
{
	if (!allowCounting)
		return;

	PC_LOCK_GUARD();
	++packetCountForID[packetId];
	sizeCountForID[packetId] += size;
}

long_t PacketCount::getPacketCount(int_t packetId)
{
	PC_LOCK_GUARD();
	auto it = packetCountForID.find(packetId);
	return it == packetCountForID.end() ? 0 : it->second;
}

long_t PacketCount::getSizeCount(int_t packetId)
{
	PC_LOCK_GUARD();
	auto it = sizeCountForID.find(packetId);
	return it == sizeCountForID.end() ? 0 : it->second;
}
