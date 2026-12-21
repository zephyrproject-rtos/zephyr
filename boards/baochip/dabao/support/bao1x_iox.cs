//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;

namespace Antmicro.Renode.Peripherals.GPIOPort
{
    // The bao1x IOX: the function, the GPIO registers and the pad configuration of the
    // sixteen pins of each of ports A to F, and eight interrupts, each of which watches
    // one pin for an edge or a level.
    //
    // Pins 0 to 95 of the peripheral are the pads, port A first: as inputs they take the
    // level that something outside the chip drives, as outputs they give the level of the
    // pad as the chip alone makes it, which is the level it drives or else its pull-up.
    // Inputs 96 to 127 are the outputs of the 32 pins of the BIO and inputs 128 to 159 their
    // output enables; outputs 96 to 127 are the inputs of the pins of the BIO. Pins of the
    // BIO are those of port B, then those of port C.
    //
    // Outputs 160 to 255 tell for pads 0 to 95 whether the chip drives the pad, and inputs
    // 160 to 255 whether the level from outside is driven or only pulled. With both, a wire
    // between two pads is two connections each way. A level from outside counts as driven
    // unless its input says otherwise, as for a button or a signal generator.
    //
    // The outputs of the peripherals on the alternate functions are not modelled: a pad
    // with an alternate function other than the BIO is not driven by the chip.
    public class Bao1xIox : BasicDoubleWordPeripheral, IKnownSize, IGPIOReceiver, INumberedGPIOOutput
    {
        public Bao1xIox(IMachine machine) : base(machine)
        {
            var pins = new Dictionary<int, IGPIO>();
            for(var i = 0; i < StrengthBase + PadCount; i++)
            {
                pins[i] = new GPIO();
            }
            Connections = pins;
            IRQ = new GPIO();

            Registers.AlternateFunction.DefineMany(this, 2 * PortCount, (register, index) => register
                .WithValueField(0, 16, out function[index], name: "AFSEL")
                .WithReservedBits(16, 16)
                .WithWriteCallback((_, __) => Update()));

            Registers.InterruptControl.DefineMany(this, InterruptCount, (register, index) => register
                .WithValueField(0, 7, out interruptPad[index], name: "INTSEL")
                .WithEnumField(7, 2, out interruptMode[index], name: "INTMODE")
                .WithFlag(9, out interruptEnable[index], name: "INTEN")
                .WithFlag(10, out wakeupEnable[index], name: "WKUPE")
                .WithReservedBits(11, 21)
                .WithWriteCallback((_, __) =>
                {
                    // The edge detector follows the pin that is now watched
                    interruptLevel[index] = WatchedLevel(index);
                    UpdateInterrupts();
                }));

            // Interrupt n has bit 7 - n
            Registers.InterruptFlags.Define(this)
                .WithValueField(0, 8, valueProviderCallback: _ => flags, writeCallback: (_, value) =>
                {
                    flags &= ~(uint)value;
                    UpdateInterrupts();
                }, name: "INTFR")
                .WithReservedBits(8, 24);

            Registers.Output.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 16, out output[index], name: "GPIOOUT")
                .WithReservedBits(16, 16)
                .WithWriteCallback((_, __) => Update()));

            Registers.OutputEnable.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 16, out outputEnable[index], name: "GPIOOE")
                .WithReservedBits(16, 16)
                .WithWriteCallback((_, __) => Update()));

            Registers.PullUp.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 16, out pullUp[index], name: "GPIOPU")
                .WithReservedBits(16, 16)
                .WithWriteCallback((_, __) => Update()), resetValue: 0xffff);

            Registers.Input.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 16, FieldMode.Read, valueProviderCallback: _ => PortLevels(index), name: "GPIOIN")
                .WithReservedBits(16, 16));

            Registers.BioSelect.Define(this)
                .WithValueField(0, 32, out bioSelect, name: "PIOSEL")
                .WithWriteCallback((_, __) => Update());

            // The pads of the model have no hysteresis, slew rate or drive strength
            Registers.SchmittTrigger.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 16, name: "GPIOCFG_SCHM")
                .WithReservedBits(16, 16));

            Registers.SlewRate.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 16, name: "GPIOCFG_RATCLR")
                .WithReservedBits(16, 16));

            Registers.DriveStrength.DefineMany(this, PortCount, (register, index) => register
                .WithValueField(0, 32, name: "GPIOCFG_DRVSEL"));

            Reset();
        }

        public void OnGPIO(int number, bool value)
        {
            lock(sync)
            {
                if(number >= 0 && number < PadCount)
                {
                    external[number] = value;
                    externallyDriven[number] = true;
                }
                else if(number >= BioOutputBase && number < BioOutputBase + BioPinCount)
                {
                    bioOutput[number - BioOutputBase] = value;
                }
                else if(number >= BioOutputEnableBase && number < BioOutputEnableBase + BioPinCount)
                {
                    bioOutputEnable[number - BioOutputEnableBase] = value;
                }
                else if(number >= StrengthBase && number < StrengthBase + PadCount)
                {
                    externalWeak[number - StrengthBase] = !value;
                }
                else
                {
                    this.Log(LogLevel.Warning, "No input {0}", number);
                    return;
                }
                Update();
            }
        }

        public override void Reset()
        {
            lock(sync)
            {
                base.Reset();
                flags = 0;
                for(var i = 0; i < PadCount; i++)
                {
                    external[i] = false;
                    externallyDriven[i] = false;
                    externalWeak[i] = false;
                }
                for(var i = 0; i < BioPinCount; i++)
                {
                    bioOutput[i] = false;
                    bioOutputEnable[i] = false;
                }
                Update();
                for(var i = 0; i < InterruptCount; i++)
                {
                    interruptLevel[i] = WatchedLevel(i);
                }
                UpdateInterrupts();
            }
        }

        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        public GPIO IRQ { get; }

        public long Size => 0x1000;

        // The level of every pad, the outputs that follow it, and the interrupts
        private void Update()
        {
            lock(sync)
            {
                for(var pad = 0; pad < PadCount; pad++)
                {
                    var port = pad / PinsPerPort;
                    var bit = 1u << (pad % PinsPerPort);
                    var pull = (pullUp[port].Value & bit) != 0;
                    var driven = false;
                    var drivenLevel = false;

                    switch(Function(pad))
                    {
                    case 0:
                        driven = (outputEnable[port].Value & bit) != 0;
                        drivenLevel = (output[port].Value & bit) != 0;
                        break;
                    case 1:
                        if(IsBioPad(pad) && BioSelected(pad - BioFirstPad))
                        {
                            driven = bioOutputEnable[pad - BioFirstPad];
                            drivenLevel = bioOutput[pad - BioFirstPad];
                        }
                        break;
                    default:
                        break;
                    }

                    if(driven)
                    {
                        level[pad] = drivenLevel;
                    }
                    else if(externallyDriven[pad] && !externalWeak[pad])
                    {
                        level[pad] = external[pad];
                    }
                    else
                    {
                        // A pull-up at either end of a wire that nothing drives
                        level[pad] = pull || (externallyDriven[pad] && external[pad]);
                    }
                    Connections[pad].Set(driven ? drivenLevel : pull);
                    Connections[StrengthBase + pad].Set(driven);
                }

                // A pin of the BIO reads its pad if it has the pad, one if the pad has
                // another function, and zero if it is not selected
                for(var pin = 0; pin < BioPinCount; pin++)
                {
                    var pad = BioFirstPad + pin;
                    var value = BioSelected(pin) && (Function(pad) != 1 || level[pad]);
                    Connections[BioOutputBase + pin].Set(value);
                }

                for(var i = 0; i < InterruptCount; i++)
                {
                    var now = WatchedLevel(i);
                    var was = interruptLevel[i];
                    interruptLevel[i] = now;
                    if(!interruptEnable[i].Value)
                    {
                        continue;
                    }
                    if((interruptMode[i].Value == InterruptMode.RisingEdge && now && !was)
                        || (interruptMode[i].Value == InterruptMode.FallingEdge && !now && was))
                    {
                        flags |= FlagOf(i);
                        // The interrupt of the IOX is a pulse at an edge
                        if(!LevelActive())
                        {
                            IRQ.Blink();
                        }
                    }
                }
                UpdateInterrupts();
            }
        }

        // The interrupt stays up for as long as a watched level lasts, and sets its flag
        private void UpdateInterrupts()
        {
            lock(sync)
            {
                for(var i = 0; i < InterruptCount; i++)
                {
                    if(LevelActive(i))
                    {
                        flags |= FlagOf(i);
                    }
                }
                IRQ.Set(LevelActive());
            }
        }

        private bool LevelActive()
        {
            for(var i = 0; i < InterruptCount; i++)
            {
                if(LevelActive(i))
                {
                    return true;
                }
            }
            return false;
        }

        private bool LevelActive(int index)
        {
            if(!interruptEnable[index].Value)
            {
                return false;
            }
            return (interruptMode[index].Value == InterruptMode.HighLevel && interruptLevel[index])
                || (interruptMode[index].Value == InterruptMode.LowLevel && !interruptLevel[index]);
        }

        private bool WatchedLevel(int index)
        {
            var pad = (int)interruptPad[index].Value;
            return pad < PadCount && level[pad];
        }

        private uint PortLevels(int port)
        {
            var value = 0u;
            for(var pin = 0; pin < PinsPerPort; pin++)
            {
                if(level[port * PinsPerPort + pin])
                {
                    value |= 1u << pin;
                }
            }
            return value;
        }

        // Two bits for each pin, eight pins in each register
        private uint Function(int pad)
        {
            return (uint)(function[pad / 8].Value >> (2 * (pad % 8))) & 0x3;
        }

        private bool BioSelected(int pin)
        {
            return (bioSelect.Value & (1u << pin)) != 0;
        }

        private static bool IsBioPad(int pad)
        {
            return pad >= BioFirstPad && pad < BioFirstPad + BioPinCount;
        }

        private static uint FlagOf(int index)
        {
            return 1u << (InterruptCount - 1 - index);
        }

        private uint flags;

        private IValueRegisterField bioSelect;

        private readonly IValueRegisterField[] function = new IValueRegisterField[2 * PortCount];
        private readonly IValueRegisterField[] output = new IValueRegisterField[PortCount];
        private readonly IValueRegisterField[] outputEnable = new IValueRegisterField[PortCount];
        private readonly IValueRegisterField[] pullUp = new IValueRegisterField[PortCount];
        private readonly IValueRegisterField[] interruptPad = new IValueRegisterField[InterruptCount];
        private readonly IEnumRegisterField<InterruptMode>[] interruptMode = new IEnumRegisterField<InterruptMode>[InterruptCount];
        private readonly IFlagRegisterField[] interruptEnable = new IFlagRegisterField[InterruptCount];
        private readonly IFlagRegisterField[] wakeupEnable = new IFlagRegisterField[InterruptCount];
        private readonly bool[] interruptLevel = new bool[InterruptCount];
        private readonly bool[] level = new bool[PadCount];
        private readonly bool[] external = new bool[PadCount];
        private readonly bool[] externallyDriven = new bool[PadCount];
        private readonly bool[] externalWeak = new bool[PadCount];
        private readonly bool[] bioOutput = new bool[BioPinCount];
        private readonly bool[] bioOutputEnable = new bool[BioPinCount];
        private readonly object sync = new object();

        private const int PortCount = 6;
        private const int PinsPerPort = 16;
        private const int PadCount = PortCount * PinsPerPort;
        private const int InterruptCount = 8;
        private const int BioPinCount = 32;
        private const int BioFirstPad = 1 * PinsPerPort;
        private const int BioOutputBase = PadCount;
        private const int BioOutputEnableBase = PadCount + BioPinCount;
        private const int StrengthBase = PadCount + 2 * BioPinCount;

        private enum InterruptMode
        {
            RisingEdge = 0,
            FallingEdge = 1,
            HighLevel = 2,
            LowLevel = 3,
        }

        private enum Registers
        {
            AlternateFunction = 0x000,
            InterruptControl = 0x100,
            InterruptFlags = 0x120,
            Output = 0x130,
            OutputEnable = 0x148,
            PullUp = 0x160,
            Input = 0x178,
            BioSelect = 0x200,
            SchmittTrigger = 0x230,
            SlewRate = 0x248,
            DriveStrength = 0x260,
        }
    }
}
