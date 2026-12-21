// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//
// Renode model of the bao1x TickTimer: a 64-bit up counter that advances
// once every clocks_per_tick + 1 clock cycles, and an alarm that stays
// asserted while the count is at or past the target.

using System;

using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Timers
{
    public class Bao1xTickTimer : BasicDoubleWordPeripheral, IKnownSize
    {
        public Bao1xTickTimer(IMachine machine, ulong frequency) : base(machine)
        {
            IRQ = new GPIO();
            counter = new ComparingTimer(machine.ClockSource, (uint)frequency, this, "ticktimer",
                ulong.MaxValue, Direction.Ascending, true, WorkMode.Periodic, true,
                ulong.MaxValue, DefaultClocksPerTick + 1, 1);
            counter.CompareReached += Update;
            DefineRegisters();
        }

        public override void Reset()
        {
            base.Reset();
            counter.Reset();
            counter.Divider = DefaultClocksPerTick + 1;
            target = 0;
            Update();
        }

        public GPIO IRQ { get; }

        public long Size => 0x24;

        private bool Alarm => target <= counter.Value;

        // The types of the frequency and of the divider of a timer differ between the
        // releases of Renode: take the type from the property.
        private static T Like<T>(T property, ulong value)
        {
            return (T)Convert.ChangeType(value, typeof(T));
        }

        private void Update()
        {
            if(!Alarm)
            {
                counter.Compare = target;
            }
            IRQ.Set(Alarm && alarmEnabled.Value);
        }

        private void DefineRegisters()
        {
            RegistersCollection.DefineRegister(0x00)
                .WithFlag(0, FieldMode.Write, name: "reset", writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        counter.Value = 0;
                        Update();
                    }
                })
                .WithReservedBits(1, 31);
            RegistersCollection.DefineRegister(0x04)
                .WithValueField(0, 32, FieldMode.Read, name: "time1",
                    valueProviderCallback: _ => counter.Value >> 32);
            RegistersCollection.DefineRegister(0x08)
                .WithValueField(0, 32, FieldMode.Read, name: "time0",
                    valueProviderCallback: _ => counter.Value & 0xFFFFFFFF);
            RegistersCollection.DefineRegister(0x0c)
                .WithValueField(0, 32, name: "msleep_target1",
                    valueProviderCallback: _ => target >> 32,
                    writeCallback: (_, value) =>
                    {
                        target = (target & 0xFFFFFFFF) | (value << 32);
                        Update();
                    });
            RegistersCollection.DefineRegister(0x10)
                .WithValueField(0, 32, name: "msleep_target0",
                    valueProviderCallback: _ => target & 0xFFFFFFFF,
                    writeCallback: (_, value) =>
                    {
                        target = (target & 0xFFFFFFFF00000000) | value;
                        Update();
                    });
            RegistersCollection.DefineRegister(0x14)
                .WithFlag(0, FieldMode.Read, name: "ev_status", valueProviderCallback: _ => Alarm)
                .WithReservedBits(1, 31);
            // The alarm is a level: writing the pending bit does not clear it
            RegistersCollection.DefineRegister(0x18)
                .WithFlag(0, FieldMode.Read | FieldMode.WriteOneToClear, name: "ev_pending",
                    valueProviderCallback: _ => Alarm)
                .WithReservedBits(1, 31);
            RegistersCollection.DefineRegister(0x1c)
                .WithFlag(0, out alarmEnabled, name: "ev_enable", writeCallback: (_, __) => Update())
                .WithReservedBits(1, 31);
            RegistersCollection.DefineRegister(0x20, DefaultClocksPerTick)
                .WithValueField(0, 32, name: "clocks_per_tick",
                    writeCallback: (_, value) =>
                        counter.Divider = Like(counter.Divider, Math.Min(value + 1, uint.MaxValue)));
        }

        private readonly ComparingTimer counter;
        private IFlagRegisterField alarmEnabled;
        private ulong target;

        private const uint DefaultClocksPerTick = 800000;
    }
}
