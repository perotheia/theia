package theia

import (
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
)

type params = json.RawMessage

// loadConfig reads {"nodes": {"<node>": {…}}} from $THEIA_CONFIG, or from
// $THEIA_CONFIG_DIR/<process>.json (default config/). No file: no config.
func loadConfig(process string) (map[string]params, error) {
	path := os.Getenv("THEIA_CONFIG")
	if path == "" {
		dir := os.Getenv("THEIA_CONFIG_DIR")
		if dir == "" {
			dir = "config"
		}
		path = filepath.Join(dir, process+".json")
	}
	b, err := os.ReadFile(path)
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var f struct {
		Nodes map[string]params `json:"nodes"`
	}
	if err := json.Unmarshal(b, &f); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return f.Nodes, nil
}

// Params fills into, a pointer to a struct, from the node's section of the config
// file. Without a section into keeps its values, so set the defaults first.
func (n *Node) Params(into any) error {
	b, ok := n.proc.config[n.name]
	if !ok {
		return nil
	}
	if err := json.Unmarshal(b, into); err != nil {
		return fmt.Errorf("params of %s: %w", n.name, err)
	}
	return nil
}
