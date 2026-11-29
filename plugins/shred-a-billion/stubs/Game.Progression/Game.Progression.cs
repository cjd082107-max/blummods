using System;
using Game.Core;
using UnityEngine;
namespace Game.Progression
{
    public class SaveService : MonoBehaviour
    {
        public SaveService(IntPtr pointer) : base(pointer) { }
        public void Register(ISaveParticipant participant) => throw null;
        public void Save() => throw null;
    }
    public class LevelService : MonoBehaviour
    {
        public LevelService(IntPtr pointer) : base(pointer) { }
        public int Level => throw null;
        public double Xp => throw null;
        public void AddXp(double xp) => throw null;
    }
    public class EconomyService : MonoBehaviour
    {
        public EconomyService(IntPtr pointer) : base(pointer) { }
        public double Dollars => throw null;
        public bool TrySpend(double cost) => throw null;
        public void Add(double amount, IncomeSource source) => throw null;
        public void Awake() => throw null;
        public void ResetRun() => throw null;
        public void ResetToNew() => throw null;
    }
}
