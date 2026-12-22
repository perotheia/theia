package theia

import (
	"errors"
	"fmt"
	"sync"

	"google.golang.org/protobuf/reflect/protoreflect"
)

// ErrLimit: a string, bytes or repeated field is longer than the C++ side's fixed
// buffer (the .options file next to the .proto). A C++ node could not decode it.
var ErrLimit = errors.New("field longer than its fixed size")

var limits sync.Map // "package.Message.field" -> Limit

// Limit is one field's fixed size in the C++ struct; 0 means none.
type Limit struct {
	Size  int // bytes a string or bytes value may have (without a string's final NUL)
	Count int // elements a repeated field may have
}

// SetLimits registers the fixed sizes of a message package. Generated code calls it.
func SetLimits(m map[string]Limit) {
	for k, v := range m {
		limits.Store(protoreflect.FullName(k), v)
	}
}

func checkLimits(m protoreflect.Message) (err error) {
	m.Range(func(f protoreflect.FieldDescriptor, v protoreflect.Value) bool {
		var l Limit
		if x, ok := limits.Load(f.FullName()); ok {
			l = x.(Limit)
		}
		one := func(v protoreflect.Value) error {
			switch f.Kind() {
			case protoreflect.StringKind:
				return tooLong(f, "bytes", len(v.String()), l.Size)
			case protoreflect.BytesKind:
				return tooLong(f, "bytes", len(v.Bytes()), l.Size)
			case protoreflect.MessageKind:
				return checkLimits(v.Message())
			}
			return nil
		}
		if !f.IsList() {
			err = one(v)
			return err == nil
		}
		list := v.List()
		err = tooLong(f, "elements", list.Len(), l.Count)
		for i := 0; err == nil && i < list.Len(); i++ {
			err = one(list.Get(i))
		}
		return err == nil
	})
	return err
}

func tooLong(f protoreflect.FieldDescriptor, unit string, n, max int) error {
	if max == 0 || n <= max {
		return nil
	}
	return fmt.Errorf("%s has %d %s, limit %d: %w", f.Name(), n, unit, max, ErrLimit)
}
