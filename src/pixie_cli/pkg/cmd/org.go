/*
 * Copyright 2018- The Pixie Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

package cmd

import (
	"context"
	"fmt"
	"os"
	"strings"

	"github.com/gofrs/uuid"
	"github.com/gogo/protobuf/types"
	log "github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"

	"px.dev/pixie/src/api/proto/cloudpb"
	"px.dev/pixie/src/api/proto/uuidpb"
	"px.dev/pixie/src/pixie_cli/pkg/auth"
	"px.dev/pixie/src/pixie_cli/pkg/components"
	"px.dev/pixie/src/pixie_cli/pkg/utils"
	utils2 "px.dev/pixie/src/utils"
)

func init() {
	OrgCmd.AddCommand(OrgP2ScrubCmd)
	OrgCmd.AddCommand(OrgUsersCmd)
	OrgCmd.AddCommand(OrgSetRoleCmd)

	OrgP2ScrubCmd.Flags().Bool("enable", false, "Enable org-wide P2 sensitive data scrubbing")
	OrgP2ScrubCmd.Flags().Bool("disable", false, "Disable org-wide P2 sensitive data scrubbing")

	OrgUsersCmd.Flags().StringP("output", "o", "", "Output format: one of: json|proto")

	OrgSetRoleCmd.Flags().String("org-admin", "", "Optionally set org admin flag (true|false)")
}

// OrgCmd is the org sub-command of the CLI.
var OrgCmd = &cobra.Command{
	Use:   "org",
	Short: "Manage organization RBAC and privacy settings",
	Run: func(cmd *cobra.Command, args []string) {
		utils.Info("Nothing here... Please execute one of the subcommands")
		_ = cmd.Help()
	},
}

// OrgP2ScrubCmd gets or toggles the org-wide P2 sensitive data scrubbing setting.
var OrgP2ScrubCmd = &cobra.Command{
	Use:   "p2-scrub",
	Short: "Show or toggle org-wide P2 sensitive data scrubbing",
	Run: func(cmd *cobra.Command, args []string) {
		enable, _ := cmd.Flags().GetBool("enable")
		disable, _ := cmd.Flags().GetBool("disable")
		if enable && disable {
			utils.Fatal("--enable and --disable are mutually exclusive")
		}

		cloudAddr := viper.GetString("cloud_addr")
		orgClient, _, orgID, ctx, err := getOrgAndUserClients(cloudAddr)
		if err != nil {
			log.WithError(err).Fatal("Failed to connect to Pixie Cloud")
		}

		var orgInfo *cloudpb.OrgInfo
		if !enable && !disable {
			orgInfo, err = orgClient.GetOrg(ctx, orgID)
			if err != nil {
				log.WithError(err).Fatal("Failed to fetch org settings")
			}
		} else {
			orgInfo, err = orgClient.UpdateOrg(ctx, &cloudpb.UpdateOrgRequest{
				ID:                 orgID,
				P2ScrubbingEnabled: &types.BoolValue{Value: enable},
			})
			if err != nil {
				log.WithError(err).Fatal("Failed to update org P2 scrubbing setting")
			}
		}

		fmt.Fprintf(os.Stdout, "p2_scrubbing_enabled: %t\n", orgInfo.P2ScrubbingEnabled)
	},
}

// OrgUsersCmd lists users in the current organization along with RBAC metadata.
var OrgUsersCmd = &cobra.Command{
	Use:   "users",
	Short: "List users in the current organization",
	Run: func(cmd *cobra.Command, args []string) {
		cloudAddr := viper.GetString("cloud_addr")
		format, _ := cmd.Flags().GetString("output")
		format = strings.ToLower(format)

		orgClient, _, orgID, ctx, err := getOrgAndUserClients(cloudAddr)
		if err != nil {
			log.WithError(err).Fatal("Failed to connect to Pixie Cloud")
		}

		resp, err := orgClient.GetUsersInOrg(ctx, &cloudpb.GetUsersInOrgRequest{
			OrgID: orgID,
		})
		if err != nil {
			log.WithError(err).Fatal("Failed to list org users")
		}

		w := components.CreateStreamWriter(format, os.Stdout)
		defer w.Finish()
		w.SetHeader("org-users", []string{"ID", "Email", "Name", "DataAccessRole", "IsOrgAdmin", "IsApproved"})
		for _, u := range resp.Users {
			role := u.DataAccessRole
			if role == "" {
				role = "every_day_debug"
			}
			fullName := strings.TrimSpace(fmt.Sprintf("%s %s", u.FirstName, u.LastName))
			_ = w.Write([]interface{}{
				utils2.UUIDFromProtoOrNil(u.ID),
				u.Email,
				fullName,
				role,
				u.IsOrgAdmin,
				u.IsApproved,
			})
		}
	},
}

// OrgSetRoleCmd sets a user's data access role and optionally org admin flag.
var OrgSetRoleCmd = &cobra.Command{
	Use:   "set-role <email-or-user-id> <every_day_debug|sensitive_data_access>",
	Short: "Set a user's data access role and optional org admin flag",
	Args:  cobra.ExactArgs(2),
	Run: func(cmd *cobra.Command, args []string) {
		target := args[0]
		role := args[1]
		if !isValidDataAccessRole(role) {
			utils.Fatalf("Invalid data access role %q: must be 'every_day_debug' or 'sensitive_data_access'", role)
		}

		orgAdminFlag, _ := cmd.Flags().GetString("org-admin")
		orgAdminVal, err := parseOptionalBoolFlag(orgAdminFlag)
		if err != nil {
			utils.Fatalf("Invalid --org-admin value %q: must be 'true' or 'false'", orgAdminFlag)
		}

		cloudAddr := viper.GetString("cloud_addr")
		orgClient, userClient, orgID, ctx, err := getOrgAndUserClients(cloudAddr)
		if err != nil {
			log.WithError(err).Fatal("Failed to connect to Pixie Cloud")
		}

		userID, err := resolveOrgUserID(ctx, orgClient, orgID, target)
		if err != nil {
			utils.WithError(err).Fatal("Failed to resolve user")
		}

		req := &cloudpb.UpdateUserRequest{
			ID:             userID,
			DataAccessRole: &types.StringValue{Value: role},
			IsOrgAdmin:     orgAdminVal,
		}
		updated, err := userClient.UpdateUser(ctx, req)
		if err != nil {
			log.WithError(err).Fatal("Failed to update user role")
		}

		utils.Infof("Updated %s: data_access_role=%s is_org_admin=%t", updated.Email, updated.DataAccessRole, updated.IsOrgAdmin)
	},
}

func getOrgAndUserClients(cloudAddr string) (cloudpb.OrganizationServiceClient, cloudpb.UserServiceClient, *uuidpb.UUID, context.Context, error) {
	creds, err := auth.LoadDefaultCredentials()
	if err != nil {
		return nil, nil, nil, nil, err
	}
	cloudConn, err := utils.GetCloudClientConnection(cloudAddr)
	if err != nil {
		return nil, nil, nil, nil, err
	}
	orgID := utils2.ProtoFromUUIDStrOrNil(creds.OrgID)
	ctx := auth.CtxWithCreds(context.Background())
	return cloudpb.NewOrganizationServiceClient(cloudConn), cloudpb.NewUserServiceClient(cloudConn), orgID, ctx, nil
}

func isValidDataAccessRole(role string) bool {
	return role == "every_day_debug" || role == "sensitive_data_access"
}

func parseOptionalBoolFlag(val string) (*types.BoolValue, error) {
	if val == "" {
		return nil, nil
	}
	switch strings.ToLower(val) {
	case "true":
		return &types.BoolValue{Value: true}, nil
	case "false":
		return &types.BoolValue{Value: false}, nil
	default:
		return nil, fmt.Errorf("expected true or false, got %q", val)
	}
}

func resolveOrgUserID(ctx context.Context, orgClient cloudpb.OrganizationServiceClient, orgID *uuidpb.UUID, target string) (*uuidpb.UUID, error) {
	if parsed, err := uuid.FromString(target); err == nil {
		return utils2.ProtoFromUUID(parsed), nil
	}

	resp, err := orgClient.GetUsersInOrg(ctx, &cloudpb.GetUsersInOrgRequest{
		OrgID: orgID,
	})
	if err != nil {
		return nil, err
	}
	for _, u := range resp.Users {
		if strings.EqualFold(u.Email, target) {
			return u.ID, nil
		}
	}
	return nil, fmt.Errorf("no user found with email %q in org", target)
}
