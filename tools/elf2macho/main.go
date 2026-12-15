// elf2macho converts the vmlinux of the kernel into a Mach-O object that links into a host program.
package main

import (
	"debug/macho"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
)

const loadCommandBuildVersionSize = 24

// The functions of the kernel that the host calls, see <asm/host.h>.
var exports = []string{
	"ish_kernel_start",
	"ish_kernel_irq_replay",
	"ish_kernel_async_irq",
	"ish_kernel_async_irq_ret",
}

func main() {
	if len(os.Args) != 4 {
		fmt.Fprintln(os.Stderr, "usage: elf2macho <vmlinux> <object built for the target> <output>")
		os.Exit(2)
	}
	err := convert(os.Args[1], os.Args[2], os.Args[3])
	if err != nil {
		fmt.Fprintln(os.Stderr, "elf2macho:", err)
		os.Exit(1)
	}
}

func convert(kernelPath string, referencePath string, outputPath string) error {
	target, err := readTarget(referencePath)
	if err != nil {
		return cause(err, "read ", referencePath)
	}
	kernel, err := os.Open(kernelPath)
	if err != nil {
		return err
	}
	defer kernel.Close()
	object, err := Convert(kernel, exports)
	if err != nil {
		return cause(err, "convert ", kernelPath)
	}
	return os.WriteFile(outputPath, object.Encode(target), 0o644)
}

// The kernel object has to carry the platform and versions of the objects it is linked with.
func readTarget(path string) (Target, error) {
	file, err := macho.Open(path)
	if err != nil {
		return Target{}, err
	}
	defer file.Close()
	for _, load := range file.Loads {
		raw := load.Raw()
		if len(raw) >= loadCommandBuildVersionSize && file.ByteOrder.Uint32(raw) == loadCommandBuildVersion {
			return Target{
				Platform:       Platform(binary.LittleEndian.Uint32(raw[8:])),
				MinimumVersion: binary.LittleEndian.Uint32(raw[12:]),
				SDKVersion:     binary.LittleEndian.Uint32(raw[16:]),
			}, nil
		}
	}
	return Target{}, errors.New("no build version")
}

func newError(message ...any) error {
	return errors.New(fmt.Sprint(message...))
}

func cause(err error, message ...any) error {
	return fmt.Errorf("%s: %w", fmt.Sprint(message...), err)
}
