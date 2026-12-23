package queue

import (
	"net/http"
	"slices"
	"time"

	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/api"
	"github.com/Rhizomatica/hermes-radio-daemon/api/internal/transport"
)

// The directory describes the same routes that queue.call uses. Only a
// successful link is evidence of a peer's signalling capabilities.
type station struct {
	Name        string           `json:"uucp_name"`
	Enabled     bool             `json:"enabled"`
	Alias       *string          `json:"alias"`
	Aliases     []string         `json:"aliases"`
	Transports  []transport.Kind `json:"transports"`
	Address     *string          `json:"ale_address"`
	WaleMapped  bool             `json:"wale_mapped"`
	Generations []string         `json:"linked_generations"`
	LastContact *time.Time       `json:"last_contact_at"`
}

func (h handlers) stations(w http.ResponseWriter, r *http.Request) {
	name := r.PathValue("uucp_name")
	calls := append(h.r.AleHistory(), h.r.AleState().Call)
	out := []station{}
	for _, s := range h.layer().Stations() {
		if name != "" && s.Name != name && !slices.Contains(s.Aliases, name) {
			continue
		}
		item := station{Name: s.Name, Enabled: true, Aliases: append([]string{}, s.Aliases...), Transports: s.Via, Generations: []string{}}
		if len(s.Aliases) > 0 {
			item.Alias = &s.Aliases[0]
		}
		if addr := transport.AleAddress(s); addr != "" {
			item.Address = &addr
			item.WaleMapped = h.r.AleWaleMapped(addr)
			for _, c := range calls {
				if c.Peer != addr || c.LinkedMs == 0 {
					continue
				}
				if !slices.Contains(item.Generations, c.Generation) {
					item.Generations = append(item.Generations, c.Generation)
				}
				at := time.UnixMilli(c.LinkedMs).UTC()
				if item.LastContact == nil || at.After(*item.LastContact) {
					item.LastContact = &at
				}
			}
		}
		if name != "" {
			api.JSON(w, http.StatusOK, item)
			return
		}
		out = append(out, item)
	}
	if name != "" {
		api.Problem(w, r, http.StatusNotFound, "not_found", "no such station", nil)
		return
	}
	api.JSON(w, http.StatusOK, map[string]any{"data": out})
}
