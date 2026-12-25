{{- define "pixie-operator.name" -}}
{{- default .Chart.Name .Values.name | trunc 63 | trimSuffix "-" -}}
{{- end -}}

{{- define "pixie-operator.fullname" -}}
{{- if contains .Chart.Name .Release.Name -}}
{{- .Release.Name | trunc 63 | trimSuffix "-" -}}
{{- else -}}
{{- printf "%s-operator" .Release.Name | trunc 63 | trimSuffix "-" -}}
{{- end -}}
{{- end -}}

{{- define "pixie-operator.labels" -}}
app.kubernetes.io/name: {{ include "pixie-operator.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
{{- end -}}

{{- define "pixie-operator.serviceAccountName" -}}
{{- if .Values.operator.serviceAccount.name -}}
{{- .Values.operator.serviceAccount.name -}}
{{- else -}}
{{- printf "%s-service-account" (include "pixie-operator.fullname" .) -}}
{{- end -}}
{{- end -}}

{{- define "pixie-operator.deleterServiceAccountName" -}}
{{- printf "%s-deleter-service-account" (include "pixie-operator.fullname" .) -}}
{{- end -}}

{{- define "pixie-operator.workloadProfilesEnabled" -}}
{{- $wp := index .Values "workloadProfiles" | default dict -}}
{{- $enabled := true -}}
{{- if hasKey $wp "enabled" -}}
{{- $enabled = $wp.enabled -}}
{{- end -}}
{{- $group := index $wp "group" | default "" -}}
{{- if and $enabled (ne $group "") -}}true{{- end -}}
{{- end -}}

{{- define "pixie-operator.mergedPatches" -}}
{{- $merged := dict -}}
{{- if .Values.patches -}}
{{- range $k, $v := .Values.patches -}}
{{- $_ := set $merged $k $v -}}
{{- end -}}
{{- end -}}
{{- if include "pixie-operator.workloadProfilesEnabled" . -}}
{{- $wp := index .Values "workloadProfiles" | default dict -}}
{{- $group := index $wp "group" | default "" -}}
{{- $version := index $wp "version" | default "v1beta1" -}}
{{- $resource := index $wp "resource" | default "runtimeprofiles" -}}
{{- $defaults := list (dict "name" "PL_WORKLOAD_PROFILE_GROUP" "value" $group) (dict "name" "PL_WORKLOAD_PROFILE_VERSION" "value" $version) (dict "name" "PL_WORKLOAD_PROFILE_RESOURCE" "value" $resource) -}}
{{- if or (not (hasKey $merged "vizier-metadata")) (not (index $merged "vizier-metadata")) -}}
{{- $patchObj := dict "spec" (dict "template" (dict "spec" (dict "containers" (list (dict "name" "app" "env" $defaults))))) -}}
{{- $_ := set $merged "vizier-metadata" (toJson $patchObj) -}}
{{- else -}}
{{- $patchObj := index $merged "vizier-metadata" | fromJson -}}
{{- $spec := index $patchObj "spec" | default dict -}}
{{- $tmpl := index $spec "template" | default dict -}}
{{- $podSpec := index $tmpl "spec" | default dict -}}
{{- $containers := index $podSpec "containers" | default list -}}
{{- $found := false -}}
{{- $newContainers := list -}}
{{- range $c := $containers -}}
{{- if eq (index $c "name") "app" -}}
{{- $found = true -}}
{{- $env := index $c "env" | default list -}}
{{- $existing := dict -}}
{{- range $e := $env -}}
{{- $_ := set $existing (index $e "name") true -}}
{{- end -}}
{{- range $d := $defaults -}}
{{- if not (hasKey $existing (index $d "name")) -}}
{{- $env = append $env $d -}}
{{- end -}}
{{- end -}}
{{- $_ := set $c "env" $env -}}
{{- end -}}
{{- $newContainers = append $newContainers $c -}}
{{- end -}}
{{- if not $found -}}
{{- $newContainers = append $newContainers (dict "name" "app" "env" $defaults) -}}
{{- end -}}
{{- $_ := set $podSpec "containers" $newContainers -}}
{{- $_ := set $tmpl "spec" $podSpec -}}
{{- $_ := set $spec "template" $tmpl -}}
{{- $_ := set $patchObj "spec" $spec -}}
{{- $_ := set $merged "vizier-metadata" (toJson $patchObj) -}}
{{- end -}}
{{- end -}}
{{- if $merged -}}
{{- toYaml $merged -}}
{{- end -}}
{{- end -}}
