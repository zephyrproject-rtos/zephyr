//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;

using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The system controller of the always-on domain of the bao1x, as far as the timers of
    // that domain need it: the divider that makes the clock of the RTC from the 32 kHz
    // clock, and the register that lets the interrupts of the domain through to the CPU.
    // Inputs 0 to 5 of the peripheral are those interrupts: the reset of the watchdog, the
    // RTC, the timer unit, the watchdog, the keypad and the wake-up. The power management
    // registers, from 0x10 on, are not modelled.
    public class Bao1x_AO_Sysctrl : BasicDoubleWordPeripheral, IKnownSize, IGPIOReceiver
    {
        public Bao1x_AO_Sysctrl(IMachine machine, Bao1x_RTC rtc = null) : base(machine)
        {
            this.rtc = rtc;
            IRQ = new GPIO();

            Registers.Control.Define(this, 0x6)
                .WithFlag(0, name: "clk32ksel")
                .WithFlag(1, name: "pdisoen")
                .WithFlag(2, name: "pclkicg")
                .WithReservedBits(3, 29);

            // The clock of the RTC changes level every CLK1HZFD + 1 cycles of the 32 kHz clock
            Registers.Clk1HzDivider.Define(this, 0x3FFF)
                .WithValueField(0, 14, out clk1HzDivider, name: "clk1hzfd")
                .WithReservedBits(14, 18)
                .WithWriteCallback((_, __) => UpdateRtc());

            Registers.WakeupMask.Define(this)
                .WithValueField(0, 8, out interruptEnable, name: "inten")
                .WithValueField(8, 10, name: "wkupmask")
                .WithReservedBits(18, 14)
                .WithWriteCallback((_, __) => Update());

            Registers.ResetMask.Define(this, 0x1F)
                .WithValueField(0, 5, name: "rstcrmask")
                .WithReservedBits(5, 27);
        }

        public void OnGPIO(int number, bool value)
        {
            if(number < 0 || number >= InputCount)
            {
                this.Log(LogLevel.Warning, "The always-on domain has no interrupt {0}", number);
                return;
            }
            var bit = 1u << number;
            inputs = value ? inputs | bit : inputs & ~bit;
            Update();
        }

        public override void Reset()
        {
            base.Reset();
            inputs = 0;
            Update();
            UpdateRtc();
        }

        public GPIO IRQ { get; }

        public long Size => 0x1000;

        private void Update()
        {
            IRQ.Set((inputs & (uint)interruptEnable.Value) != 0);
        }

        private void UpdateRtc()
        {
            if(rtc != null)
            {
                rtc.Divider = 2 * (clk1HzDivider.Value + 1);
            }
        }

        private IValueRegisterField clk1HzDivider;
        private IValueRegisterField interruptEnable;
        private uint inputs;

        private readonly Bao1x_RTC rtc;

        private const int InputCount = 6;

        private enum Registers
        {
            Control = 0x00,
            Clk1HzDivider = 0x04,
            WakeupMask = 0x08,
            ResetMask = 0x0C,
        }
    }
}

namespace Antmicro.Renode.Peripherals.Timers
{
    // The RTC of the bao1x: a 32-bit counter of the periods of a clock that the system
    // controller of the always-on domain divides from the 32 kHz clock, with a match
    // register that raises the interrupt. The frequency is that of the 32 kHz clock.
    // What the RTC does when the match register is set to the count itself is not known,
    // and the model then raises nothing until the count comes round again.
    public class Bao1x_RTC : BasicDoubleWordPeripheral, IKnownSize
    {
        public Bao1x_RTC(IMachine machine, ulong frequency) : base(machine)
        {
            IRQ = new GPIO();
            timer = new ComparingTimer(machine.ClockSource, (uint)frequency, this, "rtc", uint.MaxValue,
                Direction.Ascending, false, WorkMode.Periodic, true, 0, DefaultDivider);
            timer.CompareReached += () =>
            {
                rawInterrupt.Value = true;
                Update();
            };
            DefineRegisters();
        }

        public override void Reset()
        {
            base.Reset();
            timer.Reset();
            timer.Divider = DefaultDivider;
            Update();
        }

        public GPIO IRQ { get; }

        public long Size => 0x20;

        public ulong Divider
        {
            get => timer.Divider;
            set => timer.Divider = Like(timer.Divider, value);
        }

        // The types of the frequency and of the divider of a timer differ between the
        // releases of Renode: take the type from the property.
        private static T Like<T>(T property, ulong value)
        {
            return (T)Convert.ChangeType(value, typeof(T));
        }

        private void Update()
        {
            IRQ.Set(rawInterrupt.Value && interruptMask.Value);
        }

        private void DefineRegisters()
        {
            Registers.Data.Define(this)
                .WithValueField(0, 32, FieldMode.Read, name: "RTC_DR", valueProviderCallback: _ =>
                {
                    if(machine.SystemBus.TryGetCurrentCPU(out var cpu))
                    {
                        cpu.SyncTime();
                    }
                    return timer.Value;
                });

            Registers.Match.Define(this)
                .WithValueField(0, 32, name: "RTC_MR",
                    valueProviderCallback: _ => timer.Compare,
                    writeCallback: (_, value) => timer.Compare = value);

            Registers.Load.Define(this)
                .WithValueField(0, 32, out load, name: "RTC_LR",
                    writeCallback: (_, value) => timer.Value = value);

            // Starting an RTC that runs clears its count
            Registers.Control.Define(this)
                .WithFlag(0, name: "RTC_CR",
                    valueProviderCallback: _ => timer.Enabled,
                    writeCallback: (_, value) =>
                    {
                        if(value && timer.Enabled)
                        {
                            timer.Value = 0;
                        }
                        timer.Enabled = value;
                    })
                .WithReservedBits(1, 31);

            Registers.InterruptMask.Define(this)
                .WithFlag(0, out interruptMask, name: "RTC_IMSC")
                .WithReservedBits(1, 31)
                .WithWriteCallback((_, __) => Update());

            Registers.RawInterruptStatus.Define(this)
                .WithFlag(0, out rawInterrupt, FieldMode.Read, name: "RTC_RIS")
                .WithReservedBits(1, 31);

            Registers.MaskedInterruptStatus.Define(this)
                .WithFlag(0, FieldMode.Read, name: "RTC_MIS",
                    valueProviderCallback: _ => rawInterrupt.Value && interruptMask.Value)
                .WithReservedBits(1, 31);

            Registers.InterruptClear.Define(this)
                .WithFlag(0, FieldMode.Write, name: "RTC_ICR", writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        rawInterrupt.Value = false;
                        Update();
                    }
                })
                .WithReservedBits(1, 31);
        }

        private IValueRegisterField load;
        private IFlagRegisterField interruptMask;
        private IFlagRegisterField rawInterrupt;

        private readonly ComparingTimer timer;

        // Twice the 0x3FFF + 1 of the divider register after reset
        private const ushort DefaultDivider = 0x8000;

        private enum Registers
        {
            Data = 0x00,
            Match = 0x04,
            Load = 0x08,
            Control = 0x0C,
            InterruptMask = 0x10,
            RawInterruptStatus = 0x14,
            MaskedInterruptStatus = 0x18,
            InterruptClear = 0x1C,
        }
    }
}
