using System;
using Il2CppInterop.Runtime.InteropTypes;
namespace Game.Core
{
    // Every part of the game that is stored in the save file (money, tools, upgrades, levels, the pile...).
    public class ISaveParticipant : Il2CppObjectBase
    {
        public ISaveParticipant(IntPtr pointer) : base(pointer) { }
        public string SaveKey => throw null;
        public void ResetToNew() => throw null;
    }
    public enum IncomeSource { Hand, Bucket, Shovel, Vacuum, Magnet, AutoPump, Drone, Offline, Reward, Cheat, Heave }
}
