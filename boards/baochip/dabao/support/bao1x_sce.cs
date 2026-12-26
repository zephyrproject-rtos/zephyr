//
// Copyright (c) 2026 Baochip contributors
// SPDX-License-Identifier: Apache-2.0
//

using System;
using System.Numerics;
using System.Security.Cryptography;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    // The security and crypto engine (SCE) of the bao1x: the RAM of the engine with its
    // segments and FIFOs, the global registers, the DMA of the engine (SDMA), the hash
    // engine, the AES engine and the random number generator.
    //
    // An engine takes its operands from segments of the RAM and puts its results in others,
    // as on the chip, and it finishes within the write that starts it. The hash engine
    // knows SHA-256 and SHA-512 and the HMAC functions over them. Like the chip it does not
    // pad a message, and it takes the constants of the algorithms from its own RAM, which the
    // INIT function copies from the RAM of the engine. The random number generator fills its
    // segments with words of the random generator of the emulation, one 128 bit block every
    // chunkPeriod microseconds, when at least one noise source is enabled.
    //
    // The public key engine knows the functions that multiply, add and double a point of a
    // curve in short Weierstrass form, and those that add, subtract, multiply and invert
    // modulo a number. A function of the chip leaves a point in a form of its own, which
    // the next function takes; the model keeps such a point as its coordinates with a third
    // word that is zero for the point at infinity. The functions of the Edwards and the
    // Montgomery curves, the exponentiation and the GCD are not modelled, and neither is
    // the bug of the chip for which its drivers do a multiplication at the largest size.
    //
    // Not modelled: the ALU, whose registers hold what is written to them and whose start
    // does nothing, the RAM of the public key engine at 0x4000, the
    // RIPEMD, BLAKE2, BLAKE3 and SHA-3 functions of the hash engine, the key slot access of
    // an HMAC check, the exclusive and the secure mode with their access rules, the errors
    // of the RAMs, the tick counter, the masking of the AES engine, and the health test, the
    // post processing and the raw data buffer of the random number generator.
    public class Bao1x_SCE : IDoubleWordPeripheral, IKnownSize
    {
        public Bao1x_SCE(IMachine machine, ICPU host = null, ulong chunkPeriod = 10)
        {
            this.machine = machine;
            this.host = host;
            this.chunkPeriod = chunkPeriod;
            sysbus = machine.GetSystemBus(this);
            rng = EmulationManager.Instance.CurrentEmulation.RandomGenerator;

            TrngIRQ = new GPIO();
            AesIRQ = new GPIO();
            PkeIRQ = new GPIO();
            HashIRQ = new GPIO();
            AluIRQ = new GPIO();
            IchIRQ = new GPIO();
            SchIRQ = new GPIO();
            XchIRQ = new GPIO();
            ErrorIRQ = new GPIO();

            global = new DoubleWordRegisterCollection(this);
            sdma = new DoubleWordRegisterCollection(this);
            hash = new DoubleWordRegisterCollection(this);
            pke = new DoubleWordRegisterCollection(this);
            aes = new DoubleWordRegisterCollection(this);
            trng = new DoubleWordRegisterCollection(this);
            alu = new DoubleWordRegisterCollection(this);
            pages = new DoubleWordRegisterCollection[] { global, sdma, null, hash, pke, aes, trng, alu };

            DefineGlobalRegisters();
            DefineSdmaRegisters();
            DefineHashRegisters();
            DefineAesRegisters();
            DefineTrngRegisters();
            DefinePkeRegisters();
            DefineStubRegisters(alu, "ALU", 0x00, 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x30, 0x34, 0x38, 0x3c);

            Reset();
        }

        public uint ReadDoubleWord(long offset)
        {
            lock(locker)
            {
                if(offset < RamWindowSize)
                {
                    return ReadRam((int)(offset >> 2));
                }
                if(offset >= PkeRamStart && offset < PkeRamEnd)
                {
                    this.Log(LogLevel.Warning, "Read from the RAM of the PKE at 0x{0:X}, which is not modelled", offset);
                    return 0;
                }
                if(offset >= RegistersStart)
                {
                    var page = pages[(offset - RegistersStart) >> 12];
                    if(page != null)
                    {
                        return page.Read(offset & 0xfff);
                    }
                }
                this.Log(LogLevel.Warning, "Read from 0x{0:X}, where the engine has nothing", offset);
                return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            lock(locker)
            {
                if(offset < RamWindowSize)
                {
                    WriteRam((int)(offset >> 2), value);
                    return;
                }
                if(offset >= PkeRamStart && offset < PkeRamEnd)
                {
                    this.Log(LogLevel.Warning, "Write of 0x{1:X} to the RAM of the PKE at 0x{0:X}, which is not modelled",
                        offset, value);
                    return;
                }
                if(offset >= RegistersStart)
                {
                    var index = (int)((offset - RegistersStart) >> 12);
                    var page = pages[index];
                    if(page != null)
                    {
                        if(!Clocked(index))
                        {
                            this.Log(LogLevel.Warning, "Write of 0x{1:X} to 0x{0:X} is lost: SUBCLKEN gates the clock",
                                offset, value);
                            return;
                        }
                        page.Write(offset & 0xfff, value);
                        return;
                    }
                }
                this.Log(LogLevel.Warning, "Write of 0x{1:X} to 0x{0:X}, where the engine has nothing", offset, value);
            }
        }

        public void Reset()
        {
            lock(locker)
            {
                ResetEngines();
                // The FIFOs and their enables are not on the reset of the engine
                fifoEnable = 0;
                for(var i = 0; i < FifoCount; i++)
                {
                    ClearFifo(i);
                }
                Array.Clear(ram, 0, ram.Length);
            }
        }

        public long Size => 0x10000;

        public GPIO TrngIRQ { get; }

        public GPIO AesIRQ { get; }

        public GPIO PkeIRQ { get; }

        public GPIO HashIRQ { get; }

        public GPIO AluIRQ { get; }

        public GPIO IchIRQ { get; }

        public GPIO SchIRQ { get; }

        public GPIO XchIRQ { get; }

        // The engine raises it for errors of its RAMs, which the model does not have
        public GPIO ErrorIRQ { get; }

        private static uint Swap(uint value)
        {
            return (value << 24) | ((value & 0xff00) << 8) | ((value >> 8) & 0xff00) | (value >> 24);
        }

        private static uint RotateRight(uint value, int count)
        {
            return (value >> count) | (value << (32 - count));
        }

        private static ulong RotateRight(ulong value, int count)
        {
            return (value >> count) | (value << (64 - count));
        }

        private static BigInteger Modulo(BigInteger number, BigInteger modulus)
        {
            var result = BigInteger.Remainder(number, modulus);
            return result.Sign < 0 ? result + modulus : result;
        }

        // The inverse of a number modulo another, or zero if it has none
        private static BigInteger Inverse(BigInteger number, BigInteger modulus)
        {
            BigInteger r0 = modulus, r1 = Modulo(number, modulus), t0 = BigInteger.Zero, t1 = BigInteger.One;
            while(!r1.IsZero)
            {
                var quotient = BigInteger.Divide(r0, r1);
                var r = r0 - quotient * r1;
                var t = t0 - quotient * t1;
                r0 = r1;
                r1 = r;
                t0 = t1;
                t1 = t;
            }
            return r0.IsOne ? Modulo(t0, modulus) : BigInteger.Zero;
        }

        private static int SegmentAt(int word)
        {
            var id = -1;
            for(var i = 0; i < Segments.Length; i++)
            {
                if(word >= Segments[i].Address && word < Segments[i].Address + Segments[i].Size)
                {
                    id = i;
                }
            }
            return id;
        }

        // The reset that the engine gives itself: the registers and the state of the cores
        private void ResetEngines()
        {
            foreach(var page in pages)
            {
                page?.Reset();
            }
            doneFlags = 0;
            hashFlags = 0;
            aesFlags = 0;
            pkeFlags = 0;
            pkeState = 0;
            pkePrime = BigInteger.Zero;
            pkeCurveA = BigInteger.Zero;
            pkeModulus = BigInteger.Zero;
            trngFlags = 0;
            trngRunning = false;
            trngRun++;
            trngCount = 0;
            Array.Clear(aesKey, 0, aesKey.Length);
            aesKeyLength = 0;
        }

        // What RESETRAM clears: the RAM up to the segments of the random numbers, and the
        // RAM of the hash engine above its constants
        private void ClearRam()
        {
            Array.Clear(ram, 0, Segments[(int)SegmentId.RngA].Address);
            Array.Clear(hashRam, HashConstantWords, hashRam.Length - HashConstantWords);
            Array.Clear(aesKey, 0, aesKey.Length);
            aesKeyLength = 0;
        }

        private bool Clocked(int page)
        {
            switch(page)
            {
            case 1:
                return (subClockEnable.Value & 0x01) != 0;
            case 3:
                return (subClockEnable.Value & 0x08) != 0;
            case 4:
                return (subClockEnable.Value & 0x04) != 0;
            case 5:
                return (subClockEnable.Value & 0x02) != 0;
            case 7:
                return (subClockEnable.Value & 0x10) != 0;
            default:
                return true;
            }
        }

        private void Done(DoneFlag flag, GPIO irq)
        {
            doneFlags |= (uint)flag;
            irq.Blink();
        }

        private bool FifoEnabled(Segment segment)
        {
            return segment.Fifo >= 0 && (fifoEnable & (1u << segment.Fifo)) != 0;
        }

        private void ClearFifo(int fifo)
        {
            fifoIn[fifo] = 0;
            fifoOut[fifo] = 0;
            fifoLevel[fifo] = 0;
        }

        private uint FifoStatus(int fifo)
        {
            var segment = Segments[FifoSegments[fifo]];
            var level = fifoLevel[fifo];
            var status = 0u;
            if(level == segment.Size && !segment.Stream)
            {
                status |= 8;
            }
            if(level == segment.Size - 2)
            {
                status |= 4;
            }
            if(level == 0)
            {
                status |= 2;
            }
            if(level == 2)
            {
                status |= 1;
            }
            return ((uint)level << 4) | status;
        }

        // Takes a word from a segment. The pointer counts words from the start of the
        // segment and wraps at its end. A segment whose FIFO is enabled gives its oldest
        // word, wherever the pointer is.
        private uint Load(SegmentId id, ref int pointer)
        {
            var segment = Segments[(int)id];
            if(segment.Size == 0)
            {
                this.Log(LogLevel.Warning, "Read from the segment {0}, which has no words", id);
                return 0;
            }
            if(FifoEnabled(segment))
            {
                if(fifoLevel[segment.Fifo] == 0)
                {
                    this.Log(LogLevel.Warning, "Read from the empty FIFO {0}: the chip would wait for a word",
                        segment.Fifo);
                    return 0;
                }
                var word = ram[segment.Address + fifoOut[segment.Fifo]];
                fifoOut[segment.Fifo] = (fifoOut[segment.Fifo] + 1) % segment.Size;
                fifoLevel[segment.Fifo] = (fifoLevel[segment.Fifo] - 1) & LevelMask;
                return word;
            }
            pointer %= segment.Size;
            var value = ram[segment.Address + pointer];
            pointer = (pointer + 1) % segment.Size;
            return value;
        }

        // Puts a word in a segment, or in its FIFO if that is enabled. With xor the word is
        // combined with the one that the segment holds, which a FIFO does not do.
        private void Store(SegmentId id, ref int pointer, uint value, int swaps = 0, bool xor = false)
        {
            var segment = Segments[(int)id];
            if(segment.Size == 0)
            {
                this.Log(LogLevel.Warning, "Write to the segment {0}, which has no words", id);
                return;
            }
            if((swaps & 1) != 0)
            {
                value = Swap(value);
            }
            if(FifoEnabled(segment))
            {
                if((swaps & 2) != 0)
                {
                    value = Swap(value);
                }
                // The FIFO of a stream segment is never full: it goes on over its oldest words
                if(fifoLevel[segment.Fifo] == segment.Size && !segment.Stream)
                {
                    this.Log(LogLevel.Warning, "Write to the full FIFO {0}: the chip would wait for room", segment.Fifo);
                    return;
                }
                ram[segment.Address + fifoIn[segment.Fifo]] = value;
                fifoIn[segment.Fifo] = (fifoIn[segment.Fifo] + 1) % segment.Size;
                fifoLevel[segment.Fifo] = (fifoLevel[segment.Fifo] + 1) & LevelMask;
                return;
            }
            pointer %= segment.Size;
            if(xor)
            {
                var old = ram[segment.Address + pointer];
                value ^= (swaps & 4) != 0 ? Swap(old) : old;
            }
            if((swaps & 2) != 0)
            {
                value = Swap(value);
            }
            ram[segment.Address + pointer] = value;
            pointer = (pointer + 1) % segment.Size;
        }

        private uint ReadRam(int word)
        {
            var id = SegmentAt(word);
            if(id < 0)
            {
                this.Log(LogLevel.Warning, "Read from word {0} of the RAM, which is in no segment", word);
                return 0;
            }
            var pointer = word - Segments[id].Address;
            var value = Load((SegmentId)id, ref pointer);
            return ahbReadSwap.Value ? Swap(value) : value;
        }

        private void WriteRam(int word, uint value)
        {
            var id = SegmentAt(word);
            if(id < 0)
            {
                this.Log(LogLevel.Warning, "Write to word {0} of the RAM, which is in no segment", word);
                return;
            }
            var pointer = word - Segments[id].Address;
            Store((SegmentId)id, ref pointer, value, (int)ahbWriteSwap.Value, ahbWriteXor.Value);
        }

        private void DefineGlobalRegisters()
        {
            GlobalRegisters.Mode.Define(global)
                .WithValueField(0, 2, out mode, writeCallback: (old, value) =>
                {
                    // The mode stays until the engine is reset
                    if(old != 0)
                    {
                        mode.Value = old;
                    }
                    else if(value != 0)
                    {
                        this.Log(LogLevel.Warning, "The exclusive and the secure mode are not modelled");
                    }
                }, name: "SCEMODE")
                .WithReservedBits(2, 30);

            GlobalRegisters.SubClockEnable.Define(global, 0x1f)
                .WithValueField(0, 5, out subClockEnable, name: "SUBCLKEN")
                .WithReservedBits(5, 27);

            GlobalRegisters.AhbOptions.Define(global)
                .WithValueField(0, 3, out ahbWriteSwap, name: "WRITE_SWAP")
                .WithFlag(3, out ahbWriteXor, name: "WRITE_XOR")
                .WithFlag(4, out ahbReadSwap, name: "READ_SWAP")
                .WithReservedBits(5, 27);

            GlobalRegisters.Busy.Define(global)
                .WithFlag(0, FieldMode.Read, valueProviderCallback: _ => trngRunning, name: "TRNG")
                .WithValueField(1, 8, FieldMode.Read, valueProviderCallback: _ => 0, name: "BUSY")
                .WithReservedBits(9, 23);

            GlobalRegisters.Done.Define(global)
                .WithValueField(0, 8, valueProviderCallback: _ => doneFlags,
                    writeCallback: (_, value) => doneFlags &= ~(uint)value, name: "DONE")
                .WithReservedBits(8, 24);

            GlobalRegisters.Error.Define(global)
                .WithValueField(0, 8, valueProviderCallback: _ => 0, name: "ERR")
                .WithReservedBits(8, 24);

            GlobalRegisters.ResetRam.Define(global)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value == ResetAction)
                    {
                        // The engine clears its RAM when it leaves its reset
                        ResetEngines();
                        ClearRam();
                    }
                    else if(value == ClearAction)
                    {
                        ClearRam();
                    }
                }, name: "RESETRAM");

            GlobalRegisters.TickCycle.Define(global)
                .WithValueField(0, 8, name: "TICKCYC")
                .WithReservedBits(8, 24);

            GlobalRegisters.TickCount.Define(global)
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => 0, name: "TICKCNT");

            GlobalRegisters.FifoEnable.Define(global)
                .WithValueField(0, 6, valueProviderCallback: _ => fifoEnable,
                    writeCallback: (_, value) => fifoEnable = (uint)value, name: "FIFOEN")
                .WithReservedBits(6, 26);

            GlobalRegisters.FifoClear.Define(global)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value >= FifoClearAction && value < FifoClearAction + FifoCount)
                    {
                        ClearFifo((int)(value - FifoClearAction));
                    }
                }, name: "FIFOCLR");

            GlobalRegisters.FifoCount0.DefineMany(global, FifoCount, (register, i) => register
                .WithValueField(0, 16, FieldMode.Read, valueProviderCallback: _ => FifoStatus(i), name: "FIFOCNT")
                .WithReservedBits(16, 16));

            GlobalRegisters.AccessError.Define(global)
                .WithValueField(0, 8, valueProviderCallback: _ => 0, name: "FRACERR")
                .WithReservedBits(8, 24);

            // The most significant bit of the trust state is always set
            GlobalRegisters.TrustState0.DefineMany(global, 4, (register, i) => register
                .WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => i == 0 ? 0x80000000 : 0, name: "TS"));
        }

        private void DefineSdmaRegisters()
        {
            SdmaRegisters.Start.Define(sdma)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    switch(value)
                    {
                    case 0x5a:
                        RunInternalChannel();
                        break;
                    case 0xa5:
                        RunBusChannel(0);
                        break;
                    case 0xaa:
                        RunBusChannel(1);
                        break;
                    default:
                        break;
                    }
                }, name: "CHSTART_AR");

            for(var i = 0; i < 2; i++)
            {
                var channel = i;
                var names = channel == 0 ? "XCHCR" : "SCHCR";
                var bank = (long)SdmaRegisters.SchFunction - (long)SdmaRegisters.XchFunction;

                sdma.DefineRegister((long)SdmaRegisters.XchFunction + channel * bank)
                    .WithFlag(0, out busWrite[channel], name: names + "_FUNC")
                    .WithReservedBits(1, 31);
                sdma.DefineRegister((long)SdmaRegisters.XchOptions + channel * bank)
                    .WithValueField(0, 3, out busInSwap[channel], name: "IN_SWAP")
                    .WithFlag(3, out busInXor[channel], name: "IN_XOR")
                    .WithFlag(4, out busOutSwap[channel], name: "OUT_SWAP")
                    .WithValueField(5, 3, name: "AXLEN")
                    .WithValueField(8, 2, name: "AXPROT")
                    .WithReservedBits(10, 22);
                sdma.DefineRegister((long)SdmaRegisters.XchAddress + channel * bank)
                    .WithValueField(0, 32, out busAddress[channel], name: names + "_AXSTART");
                sdma.DefineRegister((long)SdmaRegisters.XchSegment + channel * bank)
                    .WithValueField(0, 8, out busSegment[channel], name: names + "_SEGID")
                    .WithReservedBits(8, 24);
                sdma.DefineRegister((long)SdmaRegisters.XchPointer + channel * bank)
                    .WithValueField(0, 12, out busPointer[channel], name: names + "_SEGSTART")
                    .WithReservedBits(12, 20);
                sdma.DefineRegister((long)SdmaRegisters.XchSize + channel * bank)
                    .WithValueField(0, 30, out busSize[channel], name: names + "_TRANSIZE")
                    .WithReservedBits(30, 2);
            }

            SdmaRegisters.IchOptions.Define(sdma)
                .WithFlag(0, out internalXor, name: "XOR")
                .WithValueField(1, 3, out internalSwap, name: "SWAP")
                .WithReservedBits(4, 28);

            SdmaRegisters.IchSegments.Define(sdma)
                .WithValueField(0, 8, out internalTo, name: "WRITE_SEGID")
                .WithValueField(8, 8, out internalFrom, name: "READ_SEGID")
                .WithReservedBits(16, 16);

            SdmaRegisters.IchReadPointer.Define(sdma)
                .WithValueField(0, 12, out internalReadPointer, name: "ICHCR_RPSTART")
                .WithReservedBits(12, 20);

            SdmaRegisters.IchWritePointer.Define(sdma)
                .WithValueField(0, 12, out internalWritePointer, name: "ICHCR_WPSTART")
                .WithReservedBits(12, 20);

            SdmaRegisters.IchSize.Define(sdma)
                .WithValueField(0, 12, out internalSize, name: "ICHCR_TRANSIZE")
                .WithReservedBits(12, 20);

            SdmaRegisters.BypassMode.Define(sdma)
                .WithValueField(0, 2, out bypassMode, name: "WDATABYPASS_MODE")
                .WithReservedBits(2, 30);

            SdmaRegisters.BypassData.Define(sdma)
                .WithValueField(0, 32, out bypassData, name: "WDATABYPASS_DATA");
        }

        private void DefineHashRegisters()
        {
            HashRegisters.Function.Define(hash)
                .WithValueField(0, 8, out hashFunction, name: "HASH_CRFUNC")
                .WithReservedBits(8, 24);

            HashRegisters.Start.Define(hash)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value == StartAction)
                    {
                        RunHash();
                    }
                }, name: "HASH_AR");

            HashRegisters.State.Define(hash)
                .WithValueField(0, 8, FieldMode.Read, valueProviderCallback: _ => 0, name: "HASH_SRMFSM")
                .WithReservedBits(8, 24);

            HashRegisters.Flags.Define(hash)
                .WithValueField(0, 7, valueProviderCallback: _ => hashFlags,
                    writeCallback: (_, value) => hashFlags &= ~(uint)value, name: "HASH_FR")
                .WithReservedBits(7, 25);

            HashRegisters.Count.Define(hash)
                .WithValueField(0, 16, out hashCount, name: "HASH_OPT1")
                .WithReservedBits(16, 16);

            HashRegisters.Options.Define(hash)
                .WithFlag(0, out hashCheck, name: "SCRTCHK")
                .WithFlag(1, out hashToSob, name: "IFSOB")
                .WithFlag(2, out hashFromStart, name: "IFSTART")
                .WithFlag(3, out hashAdjustHout, name: "SCHNR0")
                .WithFlag(4, out hashAdjustSob, name: "SCHNR1")
                .WithFlag(5, out hashKeySlot, name: "TSMODE")
                .WithFlag(6, out hashSecretKey, name: "IFSKEY")
                .WithReservedBits(7, 25);

            HashRegisters.Swaps.Define(hash)
                .WithValueField(0, 8, out hashSwaps, name: "HASH_OPT3")
                .WithReservedBits(8, 24);

            HashRegisters.BlakeIncrement.Define(hash, 0x40)
                .WithValueField(0, 8, name: "HASH_OPT4")
                .WithReservedBits(8, 24);

            HashRegisters.Pointer0.DefineMany(hash, 8, (register, i) => register
                .WithValueField(0, 12, out hashPointers[i], name: "HASH_SEGPTR")
                .WithReservedBits(12, 20));

            HashRegisters.KeyIndex.Define(hash)
                .WithValueField(0, 10, name: "KEYIDX")
                .WithReservedBits(10, 22);
        }

        private void DefineAesRegisters()
        {
            AesRegisters.Function.Define(aes)
                .WithValueField(0, 8, out aesFunction, name: "AES_CRFUNC")
                .WithReservedBits(8, 24);

            AesRegisters.Start.Define(aes)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value == StartAction)
                    {
                        RunAes();
                    }
                }, name: "AES_AR");

            AesRegisters.State.Define(aes)
                .WithValueField(0, 8, FieldMode.Read, valueProviderCallback: _ => 0, name: "AES_SRMFSM")
                .WithReservedBits(8, 24);

            AesRegisters.Flags.Define(aes)
                .WithValueField(0, 4, valueProviderCallback: _ => aesFlags,
                    writeCallback: (_, value) => aesFlags &= ~(uint)value, name: "AES_FR")
                .WithReservedBits(4, 28);

            AesRegisters.Options.Define(aes)
                .WithValueField(0, 4, out aesKeySize, name: "OPT_KLEN")
                .WithValueField(4, 4, out aesMode, name: "OPT_MODE")
                .WithFlag(8, name: "OPT_IFSTART")
                .WithReservedBits(9, 23);

            AesRegisters.Count.Define(aes)
                .WithValueField(0, 16, out aesCount, name: "AES_OPT2")
                .WithReservedBits(16, 16);

            AesRegisters.Swaps.Define(aes)
                .WithValueField(0, 4, out aesSwaps, name: "SEG_SWAP")
                .WithFlag(4, out aesCounterSwap, name: "CTR_SWAP")
                .WithFlag(5, out aesCounterLast, name: "CTR_WORD3")
                .WithReservedBits(6, 26);

            AesRegisters.MaskSeed.Define(aes)
                .WithValueField(0, 32, name: "AES_MASKSEED");

            AesRegisters.MaskSeedUpdate.Define(aes)
                .WithValueField(0, 32, FieldMode.Write, name: "AES_MASKSEEDAR");

            AesRegisters.Pointer0.DefineMany(aes, 4, (register, i) => register
                .WithValueField(0, 12, out aesPointers[i], name: "AES_SEGPTR")
                .WithReservedBits(12, 20));
        }

        private void DefineTrngRegisters()
        {
            TrngRegisters.Source.Define(trng)
                .WithFlag(0, out trngLowEnable, name: "RNGLF_EN")
                .WithFlag(1, out trngHighEnable, name: "RNGHF_EN")
                .WithValueField(2, 3, name: "RNGLF_SEL")
                .WithValueField(5, 7, name: "RNGHF_CFG")
                .WithFlag(12, name: "CHAINCUT")
                .WithReservedBits(13, 19);

            TrngRegisters.Analog.Define(trng)
                .WithValueField(0, 8, out trngSourceValid, name: "CR_ANAVLD")
                .WithValueField(8, 8, out trngSourceEnable, name: "CR_ANAEN")
                .WithReservedBits(16, 16);

            TrngRegisters.PostProcessing.Define(trng)
                .WithValueField(0, 17, name: "RNG_POSTPROC")
                .WithReservedBits(17, 15);

            TrngRegisters.Options.Define(trng)
                .WithValueField(0, 16, out trngTarget, name: "OPT_RNGCNT")
                .WithFlag(16, out trngSegmentB, name: "OPT_SEGSEL")
                .WithReservedBits(17, 15);

            TrngRegisters.Status.Define(trng)
                .WithValueField(0, 16, FieldMode.Read, valueProviderCallback: _ => trngCount, name: "RNGCNT")
                .WithValueField(16, 16, FieldMode.Read, valueProviderCallback: _ => 0, name: "STATUS");

            TrngRegisters.Action.Define(trng)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    switch(value)
                    {
                    case 0x5a:
                        StartTrng();
                        break;
                    case 0xa5:
                        trngRunning = false;
                        trngRun++;
                        break;
                    default:
                        break;
                    }
                }, name: "RNG_AR");

            TrngRegisters.Flags.Define(trng)
                .WithValueField(0, 3, valueProviderCallback: _ => trngFlags,
                    writeCallback: (_, value) => trngFlags &= ~(uint)value, name: "RNG_FR")
                .WithReservedBits(3, 29);

            // The strings of the deterministic generator and the raw data buffer share
            // these addresses on the chip. Neither is modelled.
            TrngRegisters.Buffer0.DefineMany(trng, 8, (register, i) => register
                .WithValueField(0, 32, valueProviderCallback: _ =>
                {
                    this.Log(LogLevel.Warning, "Read of the raw data buffer of the TRNG, which is not modelled");
                    return 0;
                }, writeCallback: (_, __) =>
                {
                    this.Log(LogLevel.Warning, "Write to the buffers of the TRNG, which are not modelled");
                }, name: "RNG_BUF"));

            TrngRegisters.Chain0.DefineMany(trng, 4, (register, i) => register
                .WithValueField(0, 32, name: "RNG_CHAIN"));
        }

        private void DefinePkeRegisters()
        {
            PkeRegisters.Function.Define(pke)
                .WithValueField(0, 8, out pkeFunction, name: "PKE_CRFUNC")
                .WithReservedBits(8, 24);

            PkeRegisters.Start.Define(pke)
                .WithValueField(0, 32, FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value == StartAction)
                    {
                        RunPke();
                    }
                }, name: "PKE_AR");

            PkeRegisters.State.Define(pke)
                .WithValueField(0, 9, valueProviderCallback: _ => pkeState,
                    writeCallback: (_, value) => pkeState &= ~(uint)value, name: "PKE_SRMFSM")
                .WithReservedBits(9, 23);

            PkeRegisters.Flags.Define(pke)
                .WithValueField(0, 4, valueProviderCallback: _ => pkeFlags,
                    writeCallback: (_, value) => pkeFlags &= ~(uint)value, name: "PKE_FR")
                .WithReservedBits(4, 28);

            PkeRegisters.NumberBits.Define(pke)
                .WithValueField(0, 14, out pkeNumberBits, name: "OPT_NW")
                .WithReservedBits(14, 18);

            PkeRegisters.ExponentBits.Define(pke)
                .WithValueField(0, 14, out pkeExponentBits, name: "OPT_EW")
                .WithReservedBits(14, 18);

            PkeRegisters.RandomBits.Define(pke)
                .WithValueField(0, 32, name: "OPT_RW");

            PkeRegisters.Swaps.Define(pke)
                .WithValueField(0, 32, name: "PKE_OPTLTX");

            PkeRegisters.Mask.Define(pke)
                .WithValueField(0, 32, name: "PKE_OPTMASK");

            PkeRegisters.Multipliers.Define(pke)
                .WithValueField(0, 32, name: "PKE_MIMMCR");

            PkeRegisters.ConstantsPointer.Define(pke)
                .WithValueField(0, 12, out pkeConstantsPointer, name: "PKE_SEGPTR_PCON")
                .WithReservedBits(12, 20);

            PkeRegisters.Input0Pointer.Define(pke)
                .WithValueField(0, 12, out pkeInput0Pointer, name: "PKE_SEGPTR_PIB0")
                .WithReservedBits(12, 20);

            PkeRegisters.Input1Pointer.Define(pke)
                .WithValueField(0, 12, out pkeInput1Pointer, name: "PKE_SEGPTR_PIB1")
                .WithReservedBits(12, 20);

            PkeRegisters.KeyPointer.Define(pke)
                .WithValueField(0, 12, out pkeKeyPointer, name: "PKE_SEGPTR_PKB")
                .WithReservedBits(12, 20);

            PkeRegisters.OutputPointer.Define(pke)
                .WithValueField(0, 12, out pkeOutputPointer, name: "PKE_SEGPTR_POB")
                .WithReservedBits(12, 20);
        }

        // A number of the given words of a segment, least significant word first
        private BigInteger PkeNumber(SegmentId id, int pointer, int words)
        {
            var segment = Segments[(int)id];
            var bytes = new byte[4 * words + 1];
            for(var i = 0; i < words && pointer + i < segment.Size; i++)
            {
                BitConverter.GetBytes(ram[segment.Address + pointer + i]).CopyTo(bytes, 4 * i);
            }
            return new BigInteger(bytes);
        }

        private void PkeStore(int pointer, int words, BigInteger number)
        {
            var segment = Segments[(int)SegmentId.Pob];
            var bytes = number.ToByteArray();
            for(var i = 0; i < words && pointer + i < segment.Size; i++)
            {
                var word = new byte[4];
                for(var j = 0; j < 4 && 4 * i + j < bytes.Length; j++)
                {
                    word[j] = bytes[4 * i + j];
                }
                ram[segment.Address + pointer + i] = BitConverter.ToUInt32(word, 0);
            }
        }

        // The sum of two points of the curve, each null for the point at infinity
        private BigInteger[] PkeAdd(BigInteger[] a, BigInteger[] b)
        {
            if(a == null)
            {
                return b;
            }
            if(b == null)
            {
                return a;
            }
            BigInteger slope;
            if(a[0] == b[0])
            {
                if(a[1] != b[1] || a[1].IsZero)
                {
                    return null;
                }
                slope = Modulo((3 * a[0] * a[0] + pkeCurveA) * Inverse(2 * a[1], pkePrime), pkePrime);
            }
            else
            {
                slope = Modulo((b[1] - a[1]) * Inverse(b[0] - a[0], pkePrime), pkePrime);
            }
            var x = Modulo(slope * slope - a[0] - b[0], pkePrime);
            return new[] { x, Modulo(slope * (a[0] - x) - a[1], pkePrime) };
        }

        // A point in the form that the functions of the curves pass on: three numbers
        private BigInteger[] PkePoint(int pointer, int words)
        {
            if(PkeNumber(SegmentId.Pib, pointer + 2 * words, words).IsZero)
            {
                return null;
            }
            return new[] { PkeNumber(SegmentId.Pib, pointer, words), PkeNumber(SegmentId.Pib, pointer + words, words) };
        }

        private void PkeStorePoint(int words, BigInteger[] point)
        {
            var pointer = (int)pkeOutputPointer.Value;
            PkeStore(pointer, words, point == null ? BigInteger.Zero : point[0]);
            PkeStore(pointer + words, words, point == null ? BigInteger.Zero : point[1]);
            PkeStore(pointer + 2 * words, words, point == null ? BigInteger.Zero : BigInteger.One);
        }

        private void RunPke()
        {
            var words = ((int)pkeNumberBits.Value + 31) / 32;
            var constants = (int)pkeConstantsPointer.Value;
            var input0 = (int)pkeInput0Pointer.Value;
            var input1 = (int)pkeInput1Pointer.Value;
            var output = (int)pkeOutputPointer.Value;

            switch((PkeFunction)pkeFunction.Value)
            {
            case PkeFunction.CurveInit:
                pkePrime = PkeNumber(SegmentId.Pkb, constants, words);
                pkeCurveA = PkeNumber(SegmentId.Pkb, constants + words, words);
                break;
            case PkeFunction.CurveToInternal:
                // The affine point gets a third number of one
                PkeStorePoint(words, new[] { PkeNumber(SegmentId.Pib, input0, words),
                    PkeNumber(SegmentId.Pib, input0 + words, words) });
                break;
            case PkeFunction.CurveFromInternal:
            {
                var point = PkePoint(input0, words);
                PkeStore(output, words, point == null ? BigInteger.Zero : point[0]);
                PkeStore(output + words, words, point == null ? BigInteger.Zero : point[1]);
                break;
            }
            case PkeFunction.CurveDouble:
            {
                var point = PkePoint(input0, words);
                PkeStorePoint(words, pkePrime.IsZero ? null : PkeAdd(point, point));
                break;
            }
            case PkeFunction.CurveAdd:
                PkeStorePoint(words, pkePrime.IsZero ? null : PkeAdd(PkePoint(input0, words), PkePoint(input1, words)));
                break;
            case PkeFunction.CurveMultiply:
            {
                // The scalar has the bits that the register of the exponent gives
                var bits = (int)pkeExponentBits.Value;
                var scalar = PkeNumber(SegmentId.Pkb, (int)pkeKeyPointer.Value, (bits + 31) / 32);
                var point = PkePoint(input0, words);
                BigInteger[] product = null;
                for(var i = bits - 1; i >= 0 && !pkePrime.IsZero; i--)
                {
                    product = PkeAdd(product, product);
                    if(!(scalar >> i).IsEven)
                    {
                        product = PkeAdd(product, point);
                    }
                }
                PkeStorePoint(words, product);
                break;
            }
            case PkeFunction.ModulusInit:
            case PkeFunction.InverseInit:
                pkeModulus = PkeNumber(SegmentId.Pkb, constants, words);
                break;
            case PkeFunction.ModularMultiply:
            case PkeFunction.ModularAdd:
            case PkeFunction.ModularSubtract:
            {
                var x = PkeNumber(SegmentId.Pib, input0, words);
                var y = PkeNumber(SegmentId.Pib, input1, words);
                var function = (PkeFunction)pkeFunction.Value;
                var result = function == PkeFunction.ModularMultiply ? x * y
                    : function == PkeFunction.ModularAdd ? x + y : x - y;
                PkeStore(output, words, pkeModulus.IsZero ? BigInteger.Zero : Modulo(result, pkeModulus));
                break;
            }
            case PkeFunction.ModularInverse:
            {
                var inverse = pkeModulus.IsZero ? BigInteger.Zero
                    : Inverse(PkeNumber(SegmentId.Pib, input0, words), pkeModulus);
                PkeStore(output, words, inverse);
                // The engine reports an inverse only where there is one
                if(!inverse.IsZero)
                {
                    pkeState |= PkeInverseDone;
                }
                break;
            }
            default:
                this.Log(LogLevel.Warning, "Function 0x{0:X} of the PKE is not modelled", pkeFunction.Value);
                return;
            }

            pkeFlags |= PkeDone;
            Done(DoneFlag.Pke, PkeIRQ);
        }

        private void DefineStubRegisters(DoubleWordRegisterCollection collection, string block, params long[] offsets)
        {
            foreach(var offset in offsets)
            {
                var at = offset;
                collection.DefineRegister(at)
                    .WithValueField(0, 32, name: block)
                    .WithReadCallback((_, value) =>
                        this.Log(LogLevel.Warning, "Read of 0x{1:X} from register 0x{0:X} of the {2}, which is not modelled",
                            at, value, block))
                    .WithWriteCallback((_, value) =>
                        this.Log(LogLevel.Warning, "Write of 0x{1:X} to register 0x{0:X} of the {2}, which is not modelled",
                            at, value, block));
            }
        }

        // The channel that copies words from one segment to another
        private void RunInternalChannel()
        {
            if(internalFrom.Value >= (ulong)Segments.Length || internalTo.Value >= (ulong)Segments.Length)
            {
                this.Log(LogLevel.Warning, "The ICH has no segment {0} or {1}", internalFrom.Value, internalTo.Value);
                return;
            }
            var from = (int)internalReadPointer.Value;
            var to = (int)internalWritePointer.Value;
            for(var i = 0u; i < internalSize.Value; i++)
            {
                var word = Load((SegmentId)internalFrom.Value, ref from);
                Store((SegmentId)internalTo.Value, ref to, word, (int)internalSwap.Value, internalXor.Value);
            }
            Done(DoneFlag.Ich, IchIRQ);
        }

        // The two channels that copy words between a segment and the memory of the SoC
        private void RunBusChannel(int channel)
        {
            var name = channel == 0 ? "XCH" : "SCH";
            var address = busAddress[channel].Value;
            var size = busSize[channel].Value;
            var pointer = (int)busPointer[channel].Value;

            if(busSegment[channel].Value >= (ulong)Segments.Length)
            {
                this.Log(LogLevel.Warning, "The {0} has no segment {1}", name, busSegment[channel].Value);
                return;
            }
            if(address + 4 * size > BusReach)
            {
                this.Log(LogLevel.Warning, "The {0} cannot reach 0x{1:X}", name, address + 4 * size - 1);
                return;
            }
            var segment = (SegmentId)busSegment[channel].Value;
            for(var i = 0u; i < size; i++)
            {
                if(busWrite[channel].Value)
                {
                    var word = Load(segment, ref pointer);
                    if(busOutSwap[channel].Value)
                    {
                        word = Swap(word);
                    }
                    if((bypassMode.Value & (1u << channel)) != 0)
                    {
                        word = (uint)bypassData.Value;
                    }
                    sysbus.WriteDoubleWord(address + 4 * i, word, host);
                }
                else
                {
                    Store(segment, ref pointer, sysbus.ReadDoubleWord(address + 4 * i, host),
                        (int)busInSwap[channel].Value, busInXor[channel].Value);
                }
            }
            if(channel == 0)
            {
                Done(DoneFlag.Xch, XchIRQ);
            }
            else
            {
                Done(DoneFlag.Sch, SchIRQ);
            }
        }

        private bool HashSwap(int index)
        {
            return (hashSwaps.Value & (1u << index)) != 0;
        }

        // Copies words from a segment into the RAM of the hash engine
        private void HashLoad(SegmentId id, int swap, ref int pointer, int to, int count, uint xor = 0)
        {
            for(var i = 0; i < count; i++)
            {
                var word = Load(id, ref pointer);
                hashRam[to + i] = (HashSwap(swap) ? Swap(word) : word) ^ xor;
            }
        }

        // Copies the state of the hash engine to a segment, at the pointer of the results
        private void HashWriteBack(SegmentId id, int count, bool adjust)
        {
            var pointer = (int)hashPointers[HashResultPointer].Value;
            for(var i = 0; i < count; i++)
            {
                var word = hashRam[HashState + i];
                if(adjust && i == 0)
                {
                    word = (word & 0xf0ffffff) | 0x08000000;
                }
                else if(adjust && i == 7)
                {
                    word = (word & 0xffffff3f) | 0x00000040;
                }
                Store(id, ref pointer, HashSwap(HashResultPointer) ? Swap(word) : word);
            }
        }

        private void HashBlock(bool wide, bool first)
        {
            if(wide)
            {
                Sha512Block(first);
            }
            else
            {
                Sha256Block(first);
            }
        }

        private void Sha256Block(bool first)
        {
            var w = new uint[64];
            var v = new uint[8];
            var from = first ? Sha256Initial : HashState;

            for(var i = 0; i < 16; i++)
            {
                w[i] = hashRam[HashMessage + i];
            }
            for(var i = 16; i < 64; i++)
            {
                var s0 = RotateRight(w[i - 15], 7) ^ RotateRight(w[i - 15], 18) ^ (w[i - 15] >> 3);
                var s1 = RotateRight(w[i - 2], 17) ^ RotateRight(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }
            Array.Copy(hashRam, from, v, 0, 8);
            for(var i = 0; i < 64; i++)
            {
                var s1 = RotateRight(v[4], 6) ^ RotateRight(v[4], 11) ^ RotateRight(v[4], 25);
                var ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
                var t1 = v[7] + s1 + ch + hashRam[Sha256Rounds + i] + w[i];
                var s0 = RotateRight(v[0], 2) ^ RotateRight(v[0], 13) ^ RotateRight(v[0], 22);
                var t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
                Array.Copy(v, 0, v, 1, 7);
                v[4] += t1;
                v[0] = t1 + t2;
            }
            for(var i = 0; i < 8; i++)
            {
                hashRam[HashState + i] = hashRam[from + i] + v[i];
            }
        }

        // A 64 bit word of the RAM of the hash engine: its upper half comes first
        private ulong HashWide(int index)
        {
            return ((ulong)hashRam[index] << 32) | hashRam[index + 1];
        }

        private void Sha512Block(bool first)
        {
            var w = new ulong[80];
            var v = new ulong[8];
            var from = first ? Sha512Initial : HashState;

            for(var i = 0; i < 16; i++)
            {
                w[i] = HashWide(HashMessage + 2 * i);
            }
            for(var i = 16; i < 80; i++)
            {
                var s0 = RotateRight(w[i - 15], 1) ^ RotateRight(w[i - 15], 8) ^ (w[i - 15] >> 7);
                var s1 = RotateRight(w[i - 2], 19) ^ RotateRight(w[i - 2], 61) ^ (w[i - 2] >> 6);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }
            for(var i = 0; i < 8; i++)
            {
                v[i] = HashWide(from + 2 * i);
            }
            for(var i = 0; i < 80; i++)
            {
                var s1 = RotateRight(v[4], 14) ^ RotateRight(v[4], 18) ^ RotateRight(v[4], 41);
                var ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
                var t1 = v[7] + s1 + ch + HashWide(Sha512Rounds + 2 * i) + w[i];
                var s0 = RotateRight(v[0], 28) ^ RotateRight(v[0], 34) ^ RotateRight(v[0], 39);
                var t2 = s0 + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
                Array.Copy(v, 0, v, 1, 7);
                v[4] += t1;
                v[0] = t1 + t2;
            }
            for(var i = 0; i < 8; i++)
            {
                var sum = HashWide(from + 2 * i) + v[i];
                hashRam[HashState + 2 * i] = (uint)(sum >> 32);
                hashRam[HashState + 2 * i + 1] = (uint)sum;
            }
        }

        private void RunHash()
        {
            var function = (HashFunction)hashFunction.Value;
            var wide = ((uint)function & 0x0f) == 1;
            var message = wide ? 32 : 16;
            var state = wide ? 16 : 8;
            var count = (int)hashCount.Value;
            var start = hashFromStart.Value;
            var pointer = 0;
            var flags = HashFlag.Machine;

            switch(function)
            {
            case HashFunction.Init:
                // The constants lie in the RAM of the engine from its first word on, across
                // the segments
                for(var i = 0; i < HashConstantWords; i++)
                {
                    hashRam[i] = HashSwap(0) ? Swap(ram[i]) : ram[i];
                }
                flags |= HashFlag.Input;
                break;
            case HashFunction.Sha256:
            case HashFunction.Sha512:
                if(!start)
                {
                    pointer = (int)hashPointers[(int)SegmentId.Hout].Value;
                    HashLoad(SegmentId.Hout, (int)SegmentId.Hout, ref pointer, HashState, state);
                }
                pointer = (int)hashPointers[(int)SegmentId.Msg].Value;
                for(var i = 0; i <= count; i++)
                {
                    HashLoad(SegmentId.Msg, (int)SegmentId.Msg, ref pointer, HashMessage, message);
                    HashBlock(wide, start && i == 0);
                    // The engine adds the pointer of the register to the place it has reached
                    pointer += (int)hashPointers[(int)SegmentId.Msg].Value;
                }
                HashWriteBack(SegmentId.Hout, state, hashAdjustHout.Value);
                if(hashToSob.Value && !hashSecretKey.Value)
                {
                    HashWriteBack(SegmentId.Sob, state, hashAdjustSob.Value);
                }
                flags |= HashFlag.Input | HashFlag.Output | HashFlag.Core;
                break;
            case HashFunction.Hmac256KeyHash:
            case HashFunction.Hmac512KeyHash:
                if(!start)
                {
                    pointer = (int)hashPointers[(int)SegmentId.Key].Value;
                    HashLoad(SegmentId.Key, (int)SegmentId.Key, ref pointer, HashState, state);
                }
                pointer = (int)hashPointers[(int)SegmentId.Lkey].Value;
                for(var i = 0; i <= count; i++)
                {
                    HashLoad(SegmentId.Lkey, (int)SegmentId.Lkey, ref pointer, HashMessage, message);
                    HashBlock(wide, start && i == 0);
                    pointer += (int)hashPointers[(int)SegmentId.Lkey].Value;
                }
                HashWriteBack(SegmentId.Key, state, false);
                flags |= HashFlag.Input | HashFlag.Output | HashFlag.Core;
                break;
            case HashFunction.Hmac256Pass1:
            case HashFunction.Hmac512Pass1:
                if(start)
                {
                    pointer = (int)hashPointers[(int)SegmentId.Key].Value;
                    HashLoad(hashSecretKey.Value ? SegmentId.Skey : SegmentId.Key, (int)SegmentId.Key, ref pointer,
                        HashMessage, message, InnerPad);
                    HashBlock(wide, true);
                }
                else
                {
                    pointer = (int)hashPointers[(int)SegmentId.Hout].Value;
                    HashLoad(SegmentId.Hout, (int)SegmentId.Hout, ref pointer, HashState, state);
                }
                pointer = (int)hashPointers[(int)SegmentId.Msg].Value;
                for(var i = 0; i <= count; i++)
                {
                    HashLoad(SegmentId.Msg, (int)SegmentId.Msg, ref pointer, HashMessage, message);
                    HashBlock(wide, false);
                    pointer += (int)hashPointers[(int)SegmentId.Msg].Value;
                }
                HashWriteBack(SegmentId.Hout, state, hashAdjustHout.Value);
                flags |= HashFlag.Input | HashFlag.Output | HashFlag.Core;
                break;
            case HashFunction.Hmac256Pass2:
            case HashFunction.Hmac512Pass2:
                pointer = (int)hashPointers[(int)SegmentId.Key].Value;
                HashLoad(hashSecretKey.Value ? SegmentId.Skey : SegmentId.Key, (int)SegmentId.Key, ref pointer,
                    HashMessage, message, OuterPad);
                HashBlock(wide, start);
                // The inner hash, which the engine pads to one block itself
                pointer = (int)hashPointers[(int)SegmentId.Hout].Value;
                HashLoad(SegmentId.Hout, (int)SegmentId.Hout, ref pointer, HashMessage, message);
                hashRam[HashMessage + state] = 0x80000000;
                for(var i = state + 1; i < message - 1; i++)
                {
                    hashRam[HashMessage + i] = 0;
                }
                hashRam[HashMessage + message - 1] = wide ? 0x600u : 0x300u;
                HashBlock(wide, false);
                flags |= HashFlag.Input | HashFlag.Core;
                if(hashCheck.Value)
                {
                    var same = true;
                    if(hashKeySlot.Value)
                    {
                        this.Log(LogLevel.Warning, "An HMAC check against a key slot is not modelled");
                        same = false;
                    }
                    pointer = (int)hashPointers[(int)SegmentId.Scrt].Value;
                    for(var i = 0; i < state; i++)
                    {
                        var word = Load(SegmentId.Scrt, ref pointer);
                        hashRam[HashState + i] ^= HashSwap((int)SegmentId.Scrt) ? Swap(word) : word;
                        same &= hashRam[HashState + i] == 0;
                    }
                    flags |= HashFlag.CheckDone | (same ? HashFlag.CheckPass : HashFlag.CheckFail);
                }
                else
                {
                    HashWriteBack(SegmentId.Hout, state, hashAdjustHout.Value);
                    if(hashToSob.Value && !hashSecretKey.Value)
                    {
                        HashWriteBack(SegmentId.Sob, state, hashAdjustSob.Value);
                    }
                    flags |= HashFlag.Output;
                }
                break;
            default:
                this.Log(LogLevel.Warning, "The function 0x{0:X} of the hash engine is not modelled: it does not finish",
                    hashFunction.Value);
                return;
            }
            hashFlags |= (uint)flags;
            Done(DoneFlag.Hash, HashIRQ);
        }

        private void AesLoad(SegmentId id, int swap, ref int pointer, byte[] to, int words)
        {
            for(var i = 0; i < words; i++)
            {
                var word = Load(id, ref pointer);
                if((aesSwaps.Value & (1u << swap)) != 0)
                {
                    word = Swap(word);
                }
                to[4 * i] = (byte)(word >> 24);
                to[4 * i + 1] = (byte)(word >> 16);
                to[4 * i + 2] = (byte)(word >> 8);
                to[4 * i + 3] = (byte)word;
            }
        }

        private void AesStore(SegmentId id, int swap, ref int pointer, byte[] from)
        {
            for(var i = 0; i < 4; i++)
            {
                var word = ((uint)from[4 * i] << 24) | ((uint)from[4 * i + 1] << 16) | ((uint)from[4 * i + 2] << 8)
                    | from[4 * i + 3];
                Store(id, ref pointer, (aesSwaps.Value & (1u << swap)) != 0 ? Swap(word) : word);
            }
        }

        private void RunAes()
        {
            var pointer = 0;

            switch((AesFunction)aesFunction.Value)
            {
            case AesFunction.KeySchedule:
                aesKeyLength = aesKeySize.Value == 0 ? 16 : aesKeySize.Value == 1 ? 24 : 32;
                pointer = (int)aesPointers[AesKeyPointer].Value;
                AesLoad(SegmentId.Akey, AesKeyPointer, ref pointer, aesKey, aesKeyLength / 4);
                aesFlags |= (uint)(AesFlag.Machine | AesFlag.Core | AesFlag.Input);
                break;
            case AesFunction.Encrypt:
            case AesFunction.Decrypt:
                RunAesBlocks((AesFunction)aesFunction.Value == AesFunction.Decrypt);
                aesFlags |= (uint)(AesFlag.Machine | AesFlag.Core | AesFlag.Input | AesFlag.Output);
                break;
            default:
                this.Log(LogLevel.Warning, "The AES engine has no function 0x{0:X}", aesFunction.Value);
                return;
            }
            Done(DoneFlag.Aes, AesIRQ);
        }

        private void RunAesBlocks(bool decrypt)
        {
            var mode = (AesMode)aesMode.Value;
            var key = new byte[aesKeyLength == 0 ? 16 : aesKeyLength];
            var vector = new byte[16];
            var data = new byte[16];
            var next = new byte[16];
            var output = new byte[16];
            var input = (int)aesPointers[AesInputPointer].Value;
            var result = (int)aesPointers[AesOutputPointer].Value;

            if(aesKeyLength == 0)
            {
                this.Log(LogLevel.Warning, "The AES engine runs without a key schedule");
            }
            if(mode > AesMode.Cfb)
            {
                this.Log(LogLevel.Warning, "The AES engine has no mode {0}", aesMode.Value);
            }
            Array.Copy(aesKey, key, key.Length);
            using(var cipher = Aes.Create())
            {
                cipher.Mode = CipherMode.ECB;
                cipher.Padding = PaddingMode.None;
                cipher.Key = key;
                // Only ECB and CBC run the cipher backwards
                var backwards = decrypt && (mode == AesMode.Ecb || mode == AesMode.Cbc);
                using(var transform = backwards ? cipher.CreateDecryptor() : cipher.CreateEncryptor())
                {
                    for(var block = 0u; block <= aesCount.Value; block++)
                    {
                        var pointer = (int)aesPointers[AesVectorPointer].Value;
                        AesLoad(SegmentId.Akey, AesVectorPointer, ref pointer, vector, 4);
                        AesLoad(SegmentId.Aib, AesInputPointer, ref input, data, 4);
                        // The engine adds the pointer of the register to the place it has reached
                        input += (int)aesPointers[AesInputPointer].Value;

                        switch(mode)
                        {
                        case AesMode.Cbc:
                            if(decrypt)
                            {
                                output = transform.TransformFinalBlock(data, 0, 16);
                                Xor(output, vector);
                                Array.Copy(data, next, 16);
                            }
                            else
                            {
                                Xor(data, vector);
                                output = transform.TransformFinalBlock(data, 0, 16);
                                Array.Copy(output, next, 16);
                            }
                            break;
                        case AesMode.Ctr:
                            output = transform.TransformFinalBlock(vector, 0, 16);
                            Xor(output, data);
                            Array.Copy(vector, next, 16);
                            Count(next);
                            break;
                        case AesMode.Ofb:
                            output = transform.TransformFinalBlock(vector, 0, 16);
                            Array.Copy(output, next, 16);
                            Xor(output, data);
                            break;
                        case AesMode.Cfb:
                            output = transform.TransformFinalBlock(vector, 0, 16);
                            Xor(output, data);
                            Array.Copy(decrypt ? data : output, next, 16);
                            break;
                        default:
                            output = transform.TransformFinalBlock(data, 0, 16);
                            Array.Copy(vector, next, 16);
                            break;
                        }

                        pointer = (int)aesPointers[AesVectorPointer].Value;
                        AesStore(SegmentId.Akey, AesVectorPointer, ref pointer, next);
                        AesStore(SegmentId.Aob, AesOutputPointer, ref result, output);
                        result += (int)aesPointers[AesOutputPointer].Value;
                    }
                }
            }
        }

        private void Xor(byte[] to, byte[] with)
        {
            for(var i = 0; i < to.Length; i++)
            {
                to[i] ^= with[i];
            }
        }

        // Adds one to the first or the last word of the counter block, as a big or a little
        // endian number, without a carry into the other words
        private void Count(byte[] block)
        {
            var at = aesCounterLast.Value ? 12 : 0;
            var word = ((uint)block[at] << 24) | ((uint)block[at + 1] << 16) | ((uint)block[at + 2] << 8) | block[at + 3];
            word = aesCounterSwap.Value ? Swap(Swap(word) + 1) : word + 1;
            block[at] = (byte)(word >> 24);
            block[at + 1] = (byte)(word >> 16);
            block[at + 2] = (byte)(word >> 8);
            block[at + 3] = (byte)word;
        }

        private void StartTrng()
        {
            trngCount = 0;
            trngRunning = true;
            trngRun++;
            if(!trngLowEnable.Value || !trngHighEnable.Value || (trngSourceEnable.Value & trngSourceValid.Value) == 0)
            {
                this.Log(LogLevel.Warning, "The TRNG runs without a noise source: it gives no words");
                return;
            }
            ScheduleTrng(trngRun);
        }

        private void ScheduleTrng(uint run)
        {
            machine.ScheduleAction(TimeInterval.FromMicroseconds(chunkPeriod), _ => FillTrng(run));
        }

        // One block of 128 random bits, to the start of the segment or to its FIFO
        private void FillTrng(uint run)
        {
            lock(locker)
            {
                if(!trngRunning || run != trngRun)
                {
                    return;
                }
                var pointer = 0;
                var bytes = new byte[16];
                rng.NextBytes(bytes);
                for(var i = 0; i < 4; i++)
                {
                    Store(trngSegmentB.Value ? SegmentId.RngB : SegmentId.RngA, ref pointer,
                        BitConverter.ToUInt32(bytes, 4 * i));
                }
                // A count of zero in the register never matches
                if(trngCount == ((trngTarget.Value - 1) & 0xffff))
                {
                    trngCount = (trngCount + 1) & 0xffff;
                    trngRunning = false;
                    trngFlags |= 1;
                    Done(DoneFlag.Trng, TrngIRQ);
                    return;
                }
                trngCount = (trngCount + 1) & 0xffff;
                ScheduleTrng(run);
            }
        }

        private IValueRegisterField mode;
        private IValueRegisterField subClockEnable;
        private IValueRegisterField ahbWriteSwap;
        private IFlagRegisterField ahbWriteXor;
        private IFlagRegisterField ahbReadSwap;
        private IFlagRegisterField internalXor;
        private IValueRegisterField internalSwap;
        private IValueRegisterField internalTo;
        private IValueRegisterField internalFrom;
        private IValueRegisterField internalReadPointer;
        private IValueRegisterField internalWritePointer;
        private IValueRegisterField internalSize;
        private IValueRegisterField bypassMode;
        private IValueRegisterField bypassData;
        private IValueRegisterField hashFunction;
        private IValueRegisterField hashCount;
        private IFlagRegisterField hashCheck;
        private IFlagRegisterField hashToSob;
        private IFlagRegisterField hashFromStart;
        private IFlagRegisterField hashAdjustHout;
        private IFlagRegisterField hashAdjustSob;
        private IFlagRegisterField hashKeySlot;
        private IFlagRegisterField hashSecretKey;
        private IValueRegisterField hashSwaps;
        private IValueRegisterField aesFunction;
        private IValueRegisterField pkeFunction;
        private IValueRegisterField pkeNumberBits;
        private IValueRegisterField pkeExponentBits;
        private IValueRegisterField pkeConstantsPointer;
        private IValueRegisterField pkeInput0Pointer;
        private IValueRegisterField pkeInput1Pointer;
        private IValueRegisterField pkeKeyPointer;
        private IValueRegisterField pkeOutputPointer;
        private IValueRegisterField aesKeySize;
        private IValueRegisterField aesMode;
        private IValueRegisterField aesCount;
        private IValueRegisterField aesSwaps;
        private IFlagRegisterField aesCounterSwap;
        private IFlagRegisterField aesCounterLast;
        private IFlagRegisterField trngLowEnable;
        private IFlagRegisterField trngHighEnable;
        private IValueRegisterField trngSourceValid;
        private IValueRegisterField trngSourceEnable;
        private IValueRegisterField trngTarget;
        private IFlagRegisterField trngSegmentB;
        private uint fifoEnable;
        private uint doneFlags;
        private uint hashFlags;
        private uint aesFlags;
        private uint pkeFlags;
        private uint pkeState;
        private BigInteger pkePrime;
        private BigInteger pkeCurveA;
        private BigInteger pkeModulus;
        private uint trngFlags;
        private bool trngRunning;
        private uint trngRun;
        private uint trngCount;
        private int aesKeyLength;

        private readonly IMachine machine;
        private readonly ICPU host;
        private readonly ulong chunkPeriod;
        private readonly IBusController sysbus;
        private readonly PseudorandomNumberGenerator rng;
        private readonly DoubleWordRegisterCollection global;
        private readonly DoubleWordRegisterCollection sdma;
        private readonly DoubleWordRegisterCollection hash;
        private readonly DoubleWordRegisterCollection pke;
        private readonly DoubleWordRegisterCollection aes;
        private readonly DoubleWordRegisterCollection trng;
        private readonly DoubleWordRegisterCollection alu;
        private readonly DoubleWordRegisterCollection[] pages;
        private readonly object locker = new object();
        private readonly uint[] ram = new uint[RamWords];
        private readonly uint[] hashRam = new uint[768];
        private readonly byte[] aesKey = new byte[32];
        private readonly int[] fifoIn = new int[FifoCount];
        private readonly int[] fifoOut = new int[FifoCount];
        private readonly int[] fifoLevel = new int[FifoCount];
        private readonly IFlagRegisterField[] busWrite = new IFlagRegisterField[2];
        private readonly IValueRegisterField[] busInSwap = new IValueRegisterField[2];
        private readonly IFlagRegisterField[] busInXor = new IFlagRegisterField[2];
        private readonly IFlagRegisterField[] busOutSwap = new IFlagRegisterField[2];
        private readonly IValueRegisterField[] busAddress = new IValueRegisterField[2];
        private readonly IValueRegisterField[] busSegment = new IValueRegisterField[2];
        private readonly IValueRegisterField[] busPointer = new IValueRegisterField[2];
        private readonly IValueRegisterField[] busSize = new IValueRegisterField[2];
        private readonly IValueRegisterField[] hashPointers = new IValueRegisterField[8];
        private readonly IValueRegisterField[] aesPointers = new IValueRegisterField[4];

        // The segments of the RAM, in words: where each starts, how many it has, and its FIFO
        private static readonly Segment[] Segments =
        {
            new Segment(0x000, 64, 0, false),
            new Segment(0x040, 64, -1, false),
            new Segment(0x080, 64, -1, false),
            new Segment(0x0c0, 64, -1, false),
            new Segment(0x100, 128, 1, false),
            new Segment(0x180, 64, -1, false),
            new Segment(0x1c0, 64, -1, false),
            new Segment(0x200, 0, -1, false),
            new Segment(0x200, 256, -1, false),
            new Segment(0x300, 512, -1, false),
            new Segment(0x500, 0, -1, false),
            new Segment(0x500, 256, -1, false),
            new Segment(0x600, 256, -1, false),
            new Segment(0x700, 64, -1, false),
            new Segment(0x740, 64, 2, false),
            new Segment(0x780, 64, 3, false),
            new Segment(0x7c0, 256, 4, true),
            new Segment(0x8c0, 256, 5, true),
        };

        private static readonly int[] FifoSegments =
        {
            (int)SegmentId.Lkey, (int)SegmentId.Msg, (int)SegmentId.Aib, (int)SegmentId.Aob, (int)SegmentId.RngA,
            (int)SegmentId.RngB,
        };

        private const int RamWords = 0x9c0;
        private const long RamWindowSize = 0x2800;
        private const long PkeRamStart = 0x4000;
        private const long PkeRamEnd = 0x6000;
        private const long RegistersStart = 0x8000;
        // The two bus channels reach the peripherals and the memories below this address
        private const ulong BusReach = 0xa0000000;
        private const int FifoCount = 6;
        private const int LevelMask = 0xfff;
        private const uint StartAction = 0x5a;
        private const uint PkeDone = 0x1;
        private const uint PkeInverseDone = 0x100;
        private const uint ResetAction = 0x5a;
        private const uint ClearAction = 0xa5;
        private const uint FifoClearAction = 0xff00;
        // The RAM of the hash engine: the constants that INIT loads, the state, a block
        private const int HashConstantWords = 428;
        private const int Sha256Initial = 0;
        private const int Sha256Rounds = 8;
        private const int Sha512Initial = 72;
        private const int Sha512Rounds = 88;
        private const int HashState = 0x200;
        private const int HashMessage = 0x220;
        private const int HashResultPointer = 7;
        private const uint InnerPad = 0x36363636;
        private const uint OuterPad = 0x5c5c5c5c;
        private const int AesVectorPointer = 0;
        private const int AesKeyPointer = 1;
        private const int AesInputPointer = 2;
        private const int AesOutputPointer = 3;

        private struct Segment
        {
            public Segment(int address, int size, int fifo, bool stream)
            {
                Address = address;
                Size = size;
                Fifo = fifo;
                Stream = stream;
            }

            public readonly int Address;
            public readonly int Size;
            public readonly int Fifo;
            public readonly bool Stream;
        }

        private enum SegmentId
        {
            Lkey,
            Key,
            Skey,
            Scrt,
            Msg,
            Hout,
            Sob,
            Pcon,
            Pkb,
            Pib,
            Psib,
            Pob,
            Psob,
            Akey,
            Aib,
            Aob,
            RngA,
            RngB,
        }

        [Flags]
        private enum DoneFlag
        {
            Trng = 0x01,
            Aes = 0x02,
            Pke = 0x04,
            Hash = 0x08,
            Alu = 0x10,
            Ich = 0x20,
            Sch = 0x40,
            Xch = 0x80,
        }

        [Flags]
        private enum HashFlag
        {
            Machine = 0x01,
            Core = 0x02,
            Output = 0x04,
            Input = 0x08,
            CheckDone = 0x10,
            CheckPass = 0x20,
            CheckFail = 0x40,
        }

        [Flags]
        private enum AesFlag
        {
            Machine = 0x01,
            Core = 0x02,
            Output = 0x04,
            Input = 0x08,
        }

        private enum HashFunction
        {
            Sha256 = 0x00,
            Sha512 = 0x01,
            Hmac256KeyHash = 0x40,
            Hmac512KeyHash = 0x41,
            Hmac256Pass1 = 0x50,
            Hmac512Pass1 = 0x51,
            Hmac256Pass2 = 0x60,
            Hmac512Pass2 = 0x61,
            Init = 0xff,
        }

        private enum PkeFunction
        {
            CurveInit = 0x01,
            CurveToInternal = 0x04,
            CurveAdd = 0x05,
            CurveDouble = 0x06,
            CurveFromInternal = 0x07,
            CurveMultiply = 0x0b,
            ModulusInit = 0x11,
            ModularMultiply = 0x12,
            ModularInverse = 0x18,
            ModularAdd = 0x19,
            ModularSubtract = 0x1a,
            InverseInit = 0xfe,
        }

        private enum PkeRegisters
        {
            Function = 0x00,
            Start = 0x04,
            State = 0x08,
            Flags = 0x0c,
            NumberBits = 0x10,
            ExponentBits = 0x14,
            RandomBits = 0x18,
            Swaps = 0x1c,
            Mask = 0x20,
            Multipliers = 0x24,
            ConstantsPointer = 0x30,
            Input0Pointer = 0x34,
            Input1Pointer = 0x38,
            KeyPointer = 0x3c,
            OutputPointer = 0x40,
        }

        private enum AesFunction
        {
            KeySchedule = 0,
            Encrypt = 1,
            Decrypt = 2,
        }

        private enum AesMode
        {
            Ecb = 0,
            Cbc = 1,
            Ctr = 2,
            Ofb = 3,
            Cfb = 4,
        }

        private enum GlobalRegisters
        {
            Mode = 0x00,
            SubClockEnable = 0x04,
            AhbOptions = 0x08,
            Busy = 0x10,
            Done = 0x14,
            Error = 0x18,
            ResetRam = 0x1c,
            TickCycle = 0x20,
            TickCount = 0x24,
            FifoEnable = 0x30,
            FifoClear = 0x34,
            FifoCount0 = 0x40,
            AccessError = 0x60,
            TrustState0 = 0xe0,
        }

        private enum SdmaRegisters
        {
            Start = 0x00,
            XchFunction = 0x10,
            XchOptions = 0x14,
            XchAddress = 0x18,
            XchSegment = 0x1c,
            XchPointer = 0x20,
            XchSize = 0x24,
            SchFunction = 0x30,
            IchOptions = 0x50,
            IchSegments = 0x54,
            IchReadPointer = 0x58,
            IchWritePointer = 0x5c,
            IchSize = 0x60,
            BypassMode = 0x70,
            BypassData = 0x74,
        }

        private enum HashRegisters
        {
            Function = 0x00,
            Start = 0x04,
            State = 0x08,
            Flags = 0x0c,
            Count = 0x10,
            Options = 0x14,
            Swaps = 0x18,
            BlakeIncrement = 0x1c,
            Pointer0 = 0x20,
            KeyIndex = 0x60,
        }

        private enum AesRegisters
        {
            Function = 0x00,
            Start = 0x04,
            State = 0x08,
            Flags = 0x0c,
            Options = 0x10,
            Count = 0x14,
            Swaps = 0x18,
            MaskSeed = 0x20,
            MaskSeedUpdate = 0x24,
            Pointer0 = 0x30,
        }

        private enum TrngRegisters
        {
            Source = 0x00,
            Analog = 0x04,
            PostProcessing = 0x08,
            Options = 0x0c,
            Status = 0x10,
            Action = 0x14,
            Flags = 0x18,
            Buffer0 = 0x20,
            Chain0 = 0x40,
        }
    }
}
