// Package limits knows the fixed sizes of the C++ structs (nanopb's .options files): a
// C++ node cannot decode a string, bytes or repeated field that is longer. Generated
// message packages register them; the runtime checks every message before sending.
package limits

import (
	"errors"
	"fmt"
	"sync"

	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protoreflect"
)

// Err: a field is longer than its fixed size.
var Err = errors.New("field longer than its fixed size")

// Field is one field's limits: 0 means none, negative that it must be empty.
type Field struct {
	Size  int // bytes of a string or bytes value
	Count int // elements of a repeated field
}

var fields sync.Map // protoreflect.FullName -> Field

// Set registers limits by full field name, "package.Message.field".
func Set(m map[string]Field) {
	for k, v := range m {
		fields.Store(protoreflect.FullName(k), v)
	}
}

// Check returns an error that wraps Err when a field of m, at any depth, is too long.
func Check(m proto.Message) error { return check(m.ProtoReflect()) }

func check(m protoreflect.Message) (err error) {
	m.Range(func(f protoreflect.FieldDescriptor, v protoreflect.Value) bool {
		var l Field
		if x, ok := fields.Load(f.FullName()); ok {
			l = x.(Field)
		}
		one := func(v protoreflect.Value) error {
			switch f.Kind() {
			case protoreflect.StringKind:
				return tooLong(f, "bytes", len(v.String()), l.Size)
			case protoreflect.BytesKind:
				return tooLong(f, "bytes", len(v.Bytes()), l.Size)
			case protoreflect.MessageKind:
				return check(v.Message())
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

func tooLong(f protoreflect.FieldDescriptor, unit string, n, limit int) error {
	if limit == 0 || n <= max(limit, 0) {
		return nil
	}
	return fmt.Errorf("%s has %d %s, limit %d: %w", f.Name(), n, unit, max(limit, 0), Err)
}
