package main

import (
	"debug/elf"
	"encoding/binary"
)

const relocationPLT32 = elf.R_AARCH64(314)

type FixupKind int

const (
	FixupPointer FixupKind = iota
	FixupDifference32
	FixupDifference64
	FixupBranch
	FixupPage
	FixupPageOffset
	FixupGOTPage
	FixupGOTPageOffset
)

type Fixup struct {
	Kind       FixupKind
	Relocation elf.R_AARCH64
	Address    uint64
	Host       string
	Target     uint64
}

func (i *Image) Relocate() ([]Fixup, error) {
	var fixups []Fixup
	for _, entry := range i.relocations {
		converted, err := i.convert(entry)
		if err != nil {
			return nil, cause(err, entry.kind, " at ", Hexadecimal(entry.address), " against ", entry.symbol.Name)
		}
		if converted != nil {
			fixups = append(fixups, *converted)
		}
	}
	return fixups, nil
}

func (i *Image) convert(entry relocation) (*Fixup, error) {
	size := uint64(4)
	switch entry.kind {
	case elf.R_AARCH64_ABS64, elf.R_AARCH64_PREL64:
		size = 8
	case elf.R_AARCH64_ABS16, elf.R_AARCH64_PREL16:
		size = 2
	}
	source := &i.Text
	if entry.address >= i.Data.Start {
		source = &i.Data
	}
	if !source.Contains(entry.address, size) {
		return nil, newError("relocated address is outside the initialized image")
	}
	content := i.Content[entry.address-i.Text.Start:][:size]

	host, weak := "", false
	var destination *Region
	if entry.symbol.Section == elf.SHN_UNDEF {
		switch {
		case isHost(entry.symbol):
			host = entry.symbol.Name
		case elf.ST_BIND(entry.symbol.Info) == elf.STB_WEAK:
			weak = true
		default:
			return nil, newError("undefined symbol")
		}
		if entry.addend != 0 {
			return nil, newError("undefined symbol with an addend")
		}
	} else {
		var err error
		destination, err = i.symbolRegion(entry.symbol)
		if err != nil {
			return nil, err
		}
	}
	value := entry.symbol.Value + uint64(entry.addend)
	result := &Fixup{Relocation: entry.kind, Address: entry.address, Host: host, Target: value}
	local := destination == source

	switch entry.kind {
	case elf.R_AARCH64_ABS64:
		if host == "" && binary.LittleEndian.Uint64(content) != value {
			return nil, errMismatch
		}
		if host == "" && destination == nil {
			return nil, nil
		}
		if source != &i.Data {
			return nil, newError("pointer in an executable section")
		}
		if entry.address%4 != 0 {
			return nil, newError("pointer is not aligned to 4 bytes")
		}
		result.Kind = FixupPointer
		return result, nil
	case elf.R_AARCH64_ABS32, elf.R_AARCH64_ABS16:
		if host != "" || destination != nil {
			return nil, newError("truncated pointer")
		}
		var stored uint64
		if size == 4 {
			stored = uint64(binary.LittleEndian.Uint32(content))
		} else {
			stored = uint64(binary.LittleEndian.Uint16(content))
		}
		if stored != value&(1<<(8*size)-1) {
			return nil, errMismatch
		}
		return nil, nil
	case elf.R_AARCH64_PREL64, elf.R_AARCH64_PREL32, relocationPLT32:
		if destination == nil {
			return nil, newError("difference to a symbol outside the image")
		}
		result.Kind = FixupDifference32
		stored := uint64(int64(int32(binary.LittleEndian.Uint32(content))))
		if size == 8 {
			result.Kind = FixupDifference64
			stored = binary.LittleEndian.Uint64(content)
		}
		if stored != value-entry.address {
			return nil, errMismatch
		}
		if local {
			return nil, nil
		}
		return result, nil
	}

	if source != &i.Text {
		return nil, newError("instruction outside the executable sections")
	}
	instruction := binary.LittleEndian.Uint32(content)
	replace := func(instruction uint32) {
		binary.LittleEndian.PutUint32(content, instruction)
	}
	rd := instruction & 0x1f
	switch entry.kind {
	case elf.R_AARCH64_CALL26, elf.R_AARCH64_JUMP26:
		if instruction&0x7c000000 != 0x14000000 && !weak {
			return nil, errMismatch
		}
		if weak {
			return nil, nil
		}
		if host != "" {
			replace(instruction &^ 0x3ffffff)
			result.Kind = FixupBranch
			return result, nil
		}
		if !local {
			return nil, errDistance
		}
		return nil, verify(signExtend(instruction&0x3ffffff, 26)*4, value-entry.address)
	case elf.R_AARCH64_CONDBR19, elf.R_AARCH64_LD_PREL_LO19:
		if !local {
			return nil, errDistance
		}
		return nil, verify(signExtend(instruction>>5&0x7ffff, 19)*4, value-entry.address)
	case elf.R_AARCH64_TSTBR14:
		if !local {
			return nil, errDistance
		}
		return nil, verify(signExtend(instruction>>5&0x3fff, 14)*4, value-entry.address)
	case elf.R_AARCH64_ADR_PREL_LO21:
		if !local {
			return nil, errDistance
		}
		if instruction&0x9f000000 != 0x10000000 {
			return nil, errMismatch
		}
		return nil, verify(pageImmediate(instruction), value-entry.address)
	case elf.R_AARCH64_ADR_PREL_PG_HI21, elf.R_AARCH64_ADR_PREL_PG_HI21_NC, elf.R_AARCH64_ADR_GOT_PAGE:
		if instruction&0x9f000000 != 0x90000000 {
			return nil, errMismatch
		}
		if weak {
			replace(0xd2800000 | rd)
			return nil, nil
		}
		if host == "" && destination == nil {
			return nil, errDistance
		}
		got := entry.kind == elf.R_AARCH64_ADR_GOT_PAGE
		if got && entry.addend != 0 {
			return nil, newError("GOT reference with an addend")
		}
		pages := (value &^ 0xfff) - (entry.address &^ 0xfff)
		if !got && host == "" {
			err := verify(pageImmediate(instruction)<<12, pages)
			if err != nil {
				return nil, err
			}
		}
		if local {
			immediate := uint32(pages>>12) & 0x1fffff
			replace(0x90000000 | immediate&3<<29 | immediate>>2<<5 | rd)
			return nil, nil
		}
		replace(0x90000000 | rd)
		result.Kind = FixupPage
		if got && host != "" {
			result.Kind = FixupGOTPage
		}
		return result, nil
	case elf.R_AARCH64_LD64_GOT_LO12_NC:
		if instruction&0xffc00000 != 0xf9400000 {
			return nil, errMismatch
		}
		if entry.addend != 0 {
			return nil, newError("GOT reference with an addend")
		}
		switch {
		case weak:
			replace(0xd2800000 | rd)
			return nil, nil
		case host != "":
			replace(instruction &^ 0x3ffc00)
			result.Kind = FixupGOTPageOffset
			return result, nil
		case destination == nil:
			return nil, errDistance
		}
		replace(0x91000000 | uint32(value&0xfff)<<10 | instruction&0x3ff)
		return nil, nil
	}

	var scale uint32
	switch entry.kind {
	case elf.R_AARCH64_ADD_ABS_LO12_NC, elf.R_AARCH64_LDST8_ABS_LO12_NC:
	case elf.R_AARCH64_LDST16_ABS_LO12_NC:
		scale = 1
	case elf.R_AARCH64_LDST32_ABS_LO12_NC:
		scale = 2
	case elf.R_AARCH64_LDST64_ABS_LO12_NC:
		scale = 3
	case elf.R_AARCH64_LDST128_ABS_LO12_NC:
		scale = 4
	default:
		return nil, newError("unsupported relocation")
	}
	if host != "" {
		replace(instruction &^ 0x3ffc00)
		result.Kind = FixupPageOffset
		return result, nil
	}
	return nil, verify(uint64(instruction>>10&0xfff)<<scale, value&0xfff)
}

var (
	errMismatch = newError("linked content does not match the relocation, " +
		"disable linker relaxation and build-time table sorting")
	errDistance = newError("the distance to the target is not constant")
)

func verify(stored uint64, expected uint64) error {
	if stored != expected {
		return errMismatch
	}
	return nil
}

func signExtend(value uint32, bits uint) uint64 {
	return uint64(int64(value) << (64 - bits) >> (64 - bits))
}

func pageImmediate(instruction uint32) uint64 {
	return signExtend(instruction>>5&0x7ffff<<2|instruction>>29&3, 21)
}
