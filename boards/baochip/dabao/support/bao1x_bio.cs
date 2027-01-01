//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;
using System.Collections.Generic;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The bao1x BIO: starting and stopping the cores, the four FIFOs that the cores and the
    // vex core share, the events and the interrupts that follow them, the quanta, the 32
    // pins of the BIO, and the windows of host memory that the cores can access.
    //
    // A BIO core reaches the FIFOs through x16 to x19, which block while a FIFO is empty or
    // full. The model knows the instructions "mv a0, x16" to "mv a0, x19", which take a word,
    // and "mv x16, a0" to "mv x19, a0", which put one, and halts a core at one that would
    // block. For the events it knows "mv x27, a0", "mv x28, a0" and "mv x29, a0", which set
    // the mask of a core and set and clear events, and "mv a0, x30", which waits for an event.
    // "mv x20, zero" halts a core until its next quantum: the next period of its divider of
    // the BIO clock, or the next rising edge of a pin. For the pins it knows "mv x21, a0" to
    // "mv x26, a0", "mv a0, x21" and "mv a0, x26". Outputs 0 to 31 of the peripheral are the
    // levels that the pins of the BIO drive and outputs 32 to 63 their output enables, both
    // for the IOX, which gives the pads to the BIO; inputs 0 to 31 are the levels that the
    // IOX gives to the pins of the BIO. Snapping the pins to a quantum is not modelled.
    public class Bao1xBio : BasicDoubleWordPeripheral, IKnownSize, IGPIOReceiver, INumberedGPIOOutput
    {
        public Bao1xBio(IMachine machine, BaseRiscV core0, BaseRiscV core1, BaseRiscV core2, BaseRiscV core3,
            long frequency = 700000000)
            : base(machine)
        {
            this.frequency = frequency;
            cores = new BaseRiscV[] { core0, core1, core2, core3 };
            var pins = new Dictionary<int, IGPIO>();
            for(var i = 0; i < 2 * PinCount; i++)
            {
                pins[i] = new GPIO();
            }
            Connections = pins;
            IRQ0 = new GPIO();
            IRQ1 = new GPIO();
            IRQ2 = new GPIO();
            IRQ3 = new GPIO();
            irqs = new GPIO[] { IRQ0, IRQ1, IRQ2, IRQ3 };
            fifos = new Queue<uint>[FifoCount];
            for(var i = 0; i < FifoCount; i++)
            {
                fifos[i] = new Queue<uint>();
            }

            Registers.Control.Define(this)
                .WithValueField(0, 4, out enable, name: "EN")
                .WithValueField(4, 4, out restart, FieldMode.Write, name: "RESTART")
                .WithValueField(8, 4, FieldMode.Write, writeCallback: (_, value) =>
                {
                    for(var i = 0; i < cores.Length; i++)
                    {
                        if((value & (1u << i)) != 0)
                        {
                            RestartQuantum(i);
                        }
                    }
                }, name: "CLKDIV_RESTART")
                .WithReservedBits(12, 20)
                .WithWriteCallback((_, __) => Update());

            // RAM per core, number of cores, version of the design
            Registers.ConfigInfo.Define(this)
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => (4096u << 16) | (4u << 8) | 8u,
                    name: "CFGINFO");

            Registers.FifoLevel.Define(this)
                .WithValueField(0, 16, FieldMode.Read, valueProviderCallback: _ =>
                {
                    lock(fifos)
                    {
                        var levels = 0u;
                        for(var i = 0; i < FifoCount; i++)
                        {
                            levels |= (uint)fifos[i].Count << (4 * i);
                        }
                        return levels;
                    }
                }, name: "FLEVEL");

            Registers.TxFifo0.DefineMany(this, FifoCount, (register, i) => register
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) => Put(i, (uint)value),
                    name: "TXF"));

            Registers.RxFifo0.DefineMany(this, FifoCount, (register, i) => register
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ =>
                {
                    Get(i, out var value);
                    return value;
                }, name: "RXF"));

            Registers.FifoEventLevel.Define(this)
                .WithValueField(0, 32, out fifoEventLevel, name: "ELEVEL")
                .WithWriteCallback((_, __) => Wake());

            Registers.FifoEventType.Define(this)
                .WithValueField(0, 24, out fifoEventType, name: "ETYPE")
                .WithReservedBits(24, 8)
                .WithWriteCallback((_, __) => Wake());

            Registers.EventSet.Define(this)
                .WithValueField(0, 24, FieldMode.Write, writeCallback: (_, value) => ChangeEvents((uint)value, 0),
                    name: "EVENT_SET")
                .WithReservedBits(24, 8);

            Registers.EventClear.Define(this)
                .WithValueField(0, 24, FieldMode.Write, writeCallback: (_, value) => ChangeEvents(0, (uint)value),
                    name: "EVENT_CLR")
                .WithReservedBits(24, 8);

            Registers.EventStatus.Define(this)
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => Events(), name: "EVENT_STATUS");

            irqMask = new IValueRegisterField[irqs.Length];
            Registers.IrqMask0.DefineMany(this, (uint)irqs.Length, (register, i) => register
                .WithValueField(0, 32, out irqMask[i], name: "IRQMASK")
                .WithWriteCallback((_, __) => Wake()));

            Registers.IrqEdge.Define(this)
                .WithValueField(0, 4, out irqEdge, name: "IRQ_EDGE")
                .WithReservedBits(4, 28)
                .WithWriteCallback((_, __) => Wake());

            Registers.ExternalClock.Define(this)
                .WithValueField(0, 4, out useExternalClock, name: "USE_EXTCLK")
                .WithValueField(4, 5, out externalClockPin[0], name: "EXTCLK_GPIO_0")
                .WithValueField(9, 5, out externalClockPin[1], name: "EXTCLK_GPIO_1")
                .WithValueField(14, 5, out externalClockPin[2], name: "EXTCLK_GPIO_2")
                .WithValueField(19, 5, out externalClockPin[3], name: "EXTCLK_GPIO_3")
                .WithReservedBits(24, 8);

            quantumDivider = new IValueRegisterField[cores.Length];
            Registers.QuantumDivider0.DefineMany(this, (uint)cores.Length, (register, i) => register
                .WithReservedBits(0, 8)
                .WithValueField(8, 24, out quantumDivider[i], name: "QDIV")
                .WithWriteCallback((_, __) => RestartQuantum(i)));

            Registers.SyncBypass.Define(this)
                .WithValueField(0, 32, name: "SYNC_BYPASS");

            Registers.OutputEnableInvert.Define(this)
                .WithValueField(0, 32, out outputEnableInvert, name: "OE_INV")
                .WithWriteCallback((_, __) => PinsChanged());

            Registers.OutputInvert.Define(this)
                .WithValueField(0, 32, out outputInvert, name: "O_INV")
                .WithWriteCallback((_, __) => PinsChanged());

            Registers.InputInvert.Define(this)
                .WithValueField(0, 32, out inputInvert, name: "I_INV")
                .WithWriteCallback((_, __) => PinsChanged());

            Registers.PadOutput.Define(this)
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => gpioOut, name: "DBG_PADOUT");

            Registers.PadOutputEnable.Define(this)
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => gpioDir, name: "DBG_PADOE");

            Registers.MemoryGutter.Define(this)
                .WithValueField(0, 32, out memoryGutter, name: "MEM_GUTTER");

            Registers.PeripheralGutter.Define(this)
                .WithValueField(0, 32, out peripheralGutter, name: "PERI_GUTTER");

            filterBase = new IValueRegisterField[FilterCount];
            filterBounds = new IValueRegisterField[FilterCount];
            Registers.FilterBase0.DefineMany(this, FilterCount, (register, i) => register
                .WithValueField(0, 20, out filterBase[i], name: "FILTER_BASE")
                .WithReservedBits(20, 12), stepInBytes: 8);
            Registers.FilterBounds0.DefineMany(this, FilterCount, (register, i) => register
                .WithValueField(0, 20, out filterBounds[i], name: "FILTER_BOUNDS")
                .WithReservedBits(20, 12), stepInBytes: 8);

            for(var i = 0; i < cores.Length; i++)
            {
                var index = i;
                var cpu = cores[i];

                // mv x27, a0
                cpu.InstallCustomInstruction(Pattern(0x00050d93u), _ =>
                {
                    lock(fifos)
                    {
                        eventMask[index] = (uint)cpu.GetRegister(A0).RawValue;
                    }
                });

                // mv x28, a0
                cpu.InstallCustomInstruction(Pattern(0x00050e13u), _ =>
                    ChangeEvents((uint)cpu.GetRegister(A0).RawValue, 0));

                // mv x29, a0
                cpu.InstallCustomInstruction(Pattern(0x00050e93u), _ =>
                    ChangeEvents(0, (uint)cpu.GetRegister(A0).RawValue));

                // mv x20, zero
                cpu.InstallCustomInstruction(Pattern(0x00000a13u), _ => WaitQuantum(index));

                // mv x21, a0
                cpu.InstallCustomInstruction(Pattern(0x00050a93u), _ =>
                    SetPins(index, (uint)cpu.GetRegister(A0).RawValue, gpioMask[index], 0, 0));

                // mv a0, x21
                cpu.InstallCustomInstruction(Pattern(0x000a8513u), _ =>
                {
                    lock(fifos)
                    {
                        cpu.SetRegister(A0, PinInputs());
                    }
                });

                // mv x22, a0
                cpu.InstallCustomInstruction(Pattern(0x00050b13u), _ =>
                {
                    var value = (uint)cpu.GetRegister(A0).RawValue & gpioMask[index];
                    SetPins(index, value, value, 0, 0);
                });

                // mv x23, a0
                cpu.InstallCustomInstruction(Pattern(0x00050b93u), _ =>
                    SetPins(index, 0, ~(uint)cpu.GetRegister(A0).RawValue & gpioMask[index], 0, 0));

                // mv x24, a0
                cpu.InstallCustomInstruction(Pattern(0x00050c13u), _ =>
                    SetPins(index, 0, 0, (uint)cpu.GetRegister(A0).RawValue & gpioMask[index], 0));

                // mv x25, a0
                cpu.InstallCustomInstruction(Pattern(0x00050c93u), _ =>
                    SetPins(index, 0, 0, 0, (uint)cpu.GetRegister(A0).RawValue & gpioMask[index]));

                // mv x26, a0
                cpu.InstallCustomInstruction(Pattern(0x00050d13u), _ =>
                {
                    lock(fifos)
                    {
                        gpioMask[index] = (uint)cpu.GetRegister(A0).RawValue;
                    }
                });

                // mv a0, x26
                cpu.InstallCustomInstruction(Pattern(0x000d0513u), _ =>
                {
                    lock(fifos)
                    {
                        cpu.SetRegister(A0, gpioMask[index]);
                    }
                });

                // mv a0, x30
                cpu.InstallCustomInstruction(Pattern(0x000f0513u), _ =>
                {
                    lock(fifos)
                    {
                        var all = Events();
                        if((all & eventMask[index]) != 0)
                        {
                            cpu.SetRegister(A0, all);
                        }
                        else
                        {
                            Block(index);
                        }
                    }
                });
            }

            foreach(var core in cores)
            {
                for(var i = 0; i < FifoCount; i++)
                {
                    var fifo = i;
                    var cpu = core;
                    var index = Array.IndexOf(cores, core);

                    // mv a0, x16 + fifo
                    cpu.InstallCustomInstruction(Pattern(0x00080513u | ((uint)fifo << 15)), _ =>
                    {
                        if(Get(fifo, out var value))
                        {
                            cpu.SetRegister(A0, value);
                        }
                        else
                        {
                            Block(index);
                        }
                    });

                    // mv x16 + fifo, a0
                    cpu.InstallCustomInstruction(Pattern(0x00050813u | ((uint)fifo << 7)), _ =>
                    {
                        if(!Put(fifo, (uint)cpu.GetRegister(A0).RawValue))
                        {
                            Block(index);
                        }
                    });
                }
            }
        }

        public override void Reset()
        {
            base.Reset();
            lock(fifos)
            {
                foreach(var fifo in fifos)
                {
                    fifo.Clear();
                }
                Array.Clear(blocked, 0, blocked.Length);
                Array.Clear(eventMask, 0, eventMask.Length);
                events = 0;
                Array.Clear(irqLevel, 0, irqLevel.Length);
                foreach(var irq in irqs)
                {
                    irq.Unset();
                }
                Array.Clear(waitingQuantum, 0, waitingQuantum.Length);
                Array.Clear(gpioMask, 0, gpioMask.Length);
                Array.Clear(quantumOrigin, 0, quantumOrigin.Length);
                Array.Clear(quantumLag, 0, quantumLag.Length);
                gpioOut = 0;
                gpioDir = 0;
                padInputs = 0;
                lastInputs = 0;
                foreach(var pin in Connections.Values)
                {
                    pin.Unset();
                }
            }
            Update();
        }

        // A pad drives the input of a pin of the BIO
        public void OnGPIO(int number, bool value)
        {
            if(number < 0 || number >= PinCount)
            {
                return;
            }
            lock(fifos)
            {
                padInputs = value ? padInputs | (1u << number) : padInputs & ~(1u << number);
                PinsChanged();
            }
        }

        public IReadOnlyDictionary<int, IGPIO> Connections { get; }

        public long Size => 0x1000;

        // The interrupts of the BIO, each for the events of its mask
        public GPIO IRQ0 { get; }
        public GPIO IRQ1 { get; }
        public GPIO IRQ2 { get; }
        public GPIO IRQ3 { get; }

        // Where an access of a BIO core to an address of the host goes: to the address
        // itself within a window, to a gutter otherwise.
        public ulong Translate(ulong address)
        {
            var page = address >> 12;
            for(var i = 0; i < FilterCount; i++)
            {
                var end = Math.Min(filterBase[i].Value + filterBounds[i].Value, 0xFFFFFul);
                if(page >= filterBase[i].Value && page < end)
                {
                    return address;
                }
            }
            return address >= MemoryStart ? memoryGutter.Value : peripheralGutter.Value;
        }

        private static string Pattern(uint opcode)
        {
            return Convert.ToString(opcode, 2).PadLeft(32, '0');
        }

        private bool Put(int fifo, uint value)
        {
            lock(fifos)
            {
                if(fifos[fifo].Count >= FifoDepth)
                {
                    return false;
                }
                fifos[fifo].Enqueue(value);
                Wake();
                return true;
            }
        }

        private bool Get(int fifo, out uint value)
        {
            lock(fifos)
            {
                if(fifos[fifo].Count == 0)
                {
                    value = 0;
                    return false;
                }
                value = fifos[fifo].Dequeue();
                Wake();
                return true;
            }
        }

        // The events that the vex core and the cores set, and above them those that follow
        // the levels of the FIFOs
        private uint Events()
        {
            lock(fifos)
            {
                var all = events;
                for(var i = 0; i < 2 * FifoCount; i++)
                {
                    var count = (uint)fifos[i / 2].Count;
                    var level = ((uint)fifoEventLevel.Value >> (4 * i)) & 0xf;
                    var type = (uint)fifoEventType.Value;
                    if(((type >> i) & 1) != 0 && count < level
                        || ((type >> (8 + i)) & 1) != 0 && count == level
                        || ((type >> (16 + i)) & 1) != 0 && count > level)
                    {
                        all |= 1u << (24 + i);
                    }
                }
                return all;
            }
        }

        private void ChangeEvents(uint set, uint clear)
        {
            lock(fifos)
            {
                events = (events | set) & ~clear & 0xffffff;
                Wake();
            }
        }

        // Stop a core at an instruction that waits for a FIFO or for an event, to repeat it
        // once a FIFO or an event has changed
        private void Block(int core)
        {
            lock(fifos)
            {
                cores[core].PC = cores[core].PC.RawValue;
                blocked[core] = true;
                cores[core].IsHalted = true;
            }
        }

        // Something that a core can wait for or that an interrupt follows has changed
        private void Wake()
        {
            lock(fifos)
            {
                for(var i = 0; i < cores.Length; i++)
                {
                    if(blocked[i])
                    {
                        blocked[i] = false;
                        cores[i].IsHalted = (enable.Value & (1u << i)) == 0;
                    }
                }

                var all = Events();
                for(var i = 0; i < irqs.Length; i++)
                {
                    var level = (all & (uint)irqMask[i].Value) != 0;
                    if((irqEdge.Value & (1u << i)) == 0)
                    {
                        irqs[i].Set(level);
                    }
                    else if(level && !irqLevel[i])
                    {
                        irqs[i].Blink();
                    }
                    irqLevel[i] = level;
                }
            }
        }

        private void Update()
        {
            for(var i = 0; i < cores.Length; i++)
            {
                lock(fifos)
                {
                    if((restart.Value & (1u << i)) != 0)
                    {
                        // The restart of a core also clears the FIFO of its number
                        fifos[i].Clear();
                        cores[i].PC = 0;
                        blocked[i] = false;
                        waitingQuantum[i] = false;
                    }
                    cores[i].IsHalted = blocked[i] || waitingQuantum[i] || (enable.Value & (1u << i)) == 0;
                }
            }
        }

        private ulong Now()
        {
            return machine.ElapsedVirtualTime.TimeElapsed.Ticks;
        }

        // The divider of a core counts from the start of its period again
        private void RestartQuantum(int core)
        {
            lock(fifos)
            {
                quantumOrigin[core] = Now();
                quantumLag[core] = 0;
            }
        }

        // Halt a core that has written x20 until its next quantum: a rising edge of its pin,
        // or the end of the current period of its divider of the BIO clock
        private void WaitQuantum(int core)
        {
            lock(fifos)
            {
                if((useExternalClock.Value & (1u << core)) != 0)
                {
                    Pause(core);
                    return;
                }

                var divider = quantumDivider[core].Value;
                if(divider == 0)
                {
                    return;
                }

                // Nanoseconds per quantum: an integer part and a fraction in 256ths of a cycle.
                // Time advances in steps, so a core resumes late after a quantum. Its next
                // quantum counts from the time at which it should have resumed.
                var period = (double)divider / 256.0 * 1e9 / frequency;
                cores[core].SyncTime();
                var now = Now();
                var then = Math.Max(now - Math.Min(quantumLag[core], now), quantumOrigin[core]);
                var elapsed = (double)(then - quantumOrigin[core]);
                var next = quantumOrigin[core] + (ulong)Math.Ceiling((Math.Floor(elapsed / period) + 1) * period);

                if(next <= now)
                {
                    quantumLag[core] = now - next;
                    return;
                }

                Pause(core);
                machine.ScheduleAction(TimeInterval.FromNanoseconds(next - now), _ =>
                {
                    lock(fifos)
                    {
                        quantumLag[core] = Now() - Math.Min(next, Now());
                    }
                    EndQuantum(core);
                }, "bio quantum");
            }
        }

        // Halt a core after the instruction that waits for a quantum. A core that halts in
        // an instruction would execute it again.
        private void Pause(int core)
        {
            cores[core].PC = cores[core].PC.RawValue + 4;
            waitingQuantum[core] = true;
            cores[core].IsHalted = true;
        }

        private void EndQuantum(int core)
        {
            lock(fifos)
            {
                if(!waitingQuantum[core])
                {
                    return;
                }
                waitingQuantum[core] = false;
                cores[core].IsHalted = blocked[core] || (enable.Value & (1u << core)) == 0;
            }
        }

        // A core changes the outputs and directions of the pins that its mask lets it change
        private void SetPins(int core, uint value, uint mask, uint outputs, uint inputs)
        {
            lock(fifos)
            {
                gpioOut = (gpioOut & ~mask) | (value & mask);
                gpioDir = (gpioDir | outputs) & ~inputs;
                PinsChanged();
            }
        }

        // The levels of the pins as the cores read them
        private uint PinInputs()
        {
            return padInputs ^ (uint)inputInvert.Value;
        }

        // Drive the pads, and end the quanta of the cores that wait for a rising edge of a pin
        private void PinsChanged()
        {
            lock(fifos)
            {
                var driven = gpioDir ^ (uint)outputEnableInvert.Value;
                var levels = gpioOut ^ (uint)outputInvert.Value;
                for(var i = 0; i < PinCount; i++)
                {
                    Connections[i].Set((levels & (1u << i)) != 0);
                    Connections[PinCount + i].Set((driven & (1u << i)) != 0);
                }

                var inputs = PinInputs();
                var rising = inputs & ~lastInputs;
                lastInputs = inputs;
                for(var i = 0; i < cores.Length; i++)
                {
                    if(waitingQuantum[i] && (useExternalClock.Value & (1u << i)) != 0
                        && (rising & (1u << (int)externalClockPin[i].Value)) != 0)
                    {
                        EndQuantum(i);
                    }
                }
            }
        }

        private readonly BaseRiscV[] cores;
        private readonly long frequency;
        private readonly bool[] waitingQuantum = new bool[4];
        private readonly ulong[] quantumOrigin = new ulong[4];
        private readonly ulong[] quantumLag = new ulong[4];
        private readonly IValueRegisterField[] quantumDivider;
        private IValueRegisterField useExternalClock;
        private readonly IValueRegisterField[] externalClockPin = new IValueRegisterField[4];
        private readonly uint[] gpioMask = new uint[4];
        private uint gpioOut;
        private uint gpioDir;
        private uint padInputs;
        private uint lastInputs;
        private IValueRegisterField outputEnableInvert;
        private IValueRegisterField outputInvert;
        private IValueRegisterField inputInvert;
        private readonly Queue<uint>[] fifos;
        private readonly bool[] blocked = new bool[4];
        private readonly GPIO[] irqs;
        private readonly bool[] irqLevel = new bool[4];
        private readonly IValueRegisterField[] irqMask;
        private IValueRegisterField irqEdge;
        private readonly uint[] eventMask = new uint[4];
        private uint events;
        private IValueRegisterField fifoEventLevel;
        private IValueRegisterField fifoEventType;
        private IValueRegisterField enable;
        private IValueRegisterField restart;
        private IValueRegisterField memoryGutter;
        private IValueRegisterField peripheralGutter;
        private readonly IValueRegisterField[] filterBase;
        private readonly IValueRegisterField[] filterBounds;

        private const int FifoCount = 4;
        private const int FifoDepth = 8;
        private const int A0 = 10;
        private const int FilterCount = 4;
        private const int PinCount = 32;
        private const ulong MemoryStart = 0x60000000;

        private enum Registers
        {
            Control = 0x00,
            ConfigInfo = 0x04,
            FifoLevel = 0x0c,
            TxFifo0 = 0x10,
            RxFifo0 = 0x20,
            FifoEventLevel = 0x30,
            FifoEventType = 0x34,
            EventSet = 0x38,
            EventClear = 0x3c,
            EventStatus = 0x40,
            ExternalClock = 0x44,
            QuantumDivider0 = 0x50,
            SyncBypass = 0x60,
            OutputEnableInvert = 0x64,
            OutputInvert = 0x68,
            InputInvert = 0x6c,
            IrqMask0 = 0x70,
            IrqEdge = 0x80,
            PadOutput = 0x84,
            PadOutputEnable = 0x88,
            MemoryGutter = 0xa0,
            PeripheralGutter = 0xa4,
            FilterBase0 = 0xe0,
            FilterBounds0 = 0xe4,
        }
    }

    // The addresses of the host, from 0x40000000 to 0x7fffffff, as a BIO core sees them:
    // through the windows of the BIO.
    public class Bao1xBioDma : IBytePeripheral, IWordPeripheral, IDoubleWordPeripheral, IKnownSize
    {
        public Bao1xBioDma(IMachine machine, Bao1xBio bio, ICPU host)
        {
            sysbus = machine.GetSystemBus(this);
            this.bio = bio;
            this.host = host;
        }

        public byte ReadByte(long offset)
        {
            return sysbus.ReadByte(bio.Translate(Start + (ulong)offset), host);
        }

        public void WriteByte(long offset, byte value)
        {
            sysbus.WriteByte(bio.Translate(Start + (ulong)offset), value, host);
        }

        public ushort ReadWord(long offset)
        {
            return sysbus.ReadWord(bio.Translate(Start + (ulong)offset), host);
        }

        public void WriteWord(long offset, ushort value)
        {
            sysbus.WriteWord(bio.Translate(Start + (ulong)offset), value, host);
        }

        public uint ReadDoubleWord(long offset)
        {
            return sysbus.ReadDoubleWord(bio.Translate(Start + (ulong)offset), host);
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            sysbus.WriteDoubleWord(bio.Translate(Start + (ulong)offset), value, host);
        }

        public void Reset()
        {
        }

        public long Size => 0x40000000;

        private readonly IBusController sysbus;
        private readonly Bao1xBio bio;
        private readonly ICPU host;

        private const ulong Start = 0x40000000;
    }
}
