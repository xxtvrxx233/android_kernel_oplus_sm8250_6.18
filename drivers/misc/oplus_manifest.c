// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPLUS VINTF manifest procfs symlinks for ColorOS / OxygenOS ODM images.
 */
#include <linux/ctype.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/oplus_devinfo.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>

/* Qualcomm SMEM / DT /memory ddr_device_type values */
#define OPLUS_DDR_TYPE_LPDDR4	6
#define OPLUS_DDR_TYPE_LPDDR4X	7
#define OPLUS_DDR_TYPE_LPDDR5	8
#define OPLUS_DDR_TYPE_LPDDR5X	9

#define SMEM_OPLUS_PROJECT	135
#define OPLUS_OCDT_MAX_OCP	6
#define OPLUS_OCDT_FEATURE_CNT	40

struct oplus_project_bcdt {
	u32 project_no;
	u32 dtsi_no;
	u32 audio_idx;
	u8 feature[OPLUS_OCDT_FEATURE_CNT];
};

struct oplus_project_scdt {
	u32 oplus_boot_mode;
	u32 rf;
	u32 pcb;
	u8 pmic_ocp[OPLUS_OCDT_MAX_OCP];
	u8 operator_id;
	u8 reserved[15];
};

struct oplus_project_ecdt {
	u32 version;
	u32 is_confidential;
};

struct oplus_project_ocdt {
	u32 version;
	struct oplus_project_bcdt bcdt;
	struct oplus_project_scdt scdt;
	struct oplus_project_ecdt ecdt;
};

enum oplus_version_field {
	OPLUS_VER_PRJ_NAME = 1,
	OPLUS_VER_PCB_VERSION,
	OPLUS_VER_BOOTMODE,
	OPLUS_VER_RF_TYPE,
	OPLUS_VER_OPERATOR_NAME,
	OPLUS_VER_OCP,
	OPLUS_VER_SERIAL_ID,
	OPLUS_VER_ENG_VERSION,
	OPLUS_VER_CONFIDENTIAL,
	OPLUS_VER_CDT,
	OPLUS_VER_FEATURE,
};

static DEFINE_MUTEX(oplus_devinfo_lock);
static struct proc_dir_entry *oplus_devinfo_dir;
static const char *oplus_ddr_type_str = "unknown";
static u32 oplus_dt_project;
static u32 oplus_serial_id = 0xffffffffU;
static bool oplus_cdt_integrity;

static const struct oplus_project_ocdt *oplus_get_ocdt(void)
{
	static const struct oplus_project_ocdt *cached;
	size_t size = 0;
	void *addr;

	if (READ_ONCE(cached))
		return READ_ONCE(cached);

	if (!IS_ENABLED(CONFIG_QCOM_SMEM))
		return NULL;

	addr = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_OPLUS_PROJECT, &size);
	if (IS_ERR_OR_NULL(addr) || size < sizeof(*cached))
		return NULL;

	WRITE_ONCE(cached, addr);
	return addr;
}

static int oplus_version_show(struct seq_file *s, void *data)
{
	const struct oplus_project_ocdt *ocdt = oplus_get_ocdt();
	unsigned long field = (unsigned long)s->private;
	unsigned int i;
	u32 prj;

	switch (field) {
	case OPLUS_VER_PRJ_NAME:
		prj = ocdt ? ocdt->bcdt.project_no : oplus_dt_project;
		if (prj > 0x20000)
			seq_printf(s, "%X", prj);
		else
			seq_printf(s, "%u", prj);
		break;
	case OPLUS_VER_PCB_VERSION:
		seq_printf(s, "%d", ocdt ? (int)ocdt->scdt.pcb : -EINVAL);
		break;
	case OPLUS_VER_BOOTMODE:
		seq_printf(s, "%u", ocdt ? ocdt->scdt.oplus_boot_mode : 0U);
		break;
	case OPLUS_VER_RF_TYPE:
		seq_printf(s, "%d", ocdt ? (int)ocdt->scdt.rf : -EINVAL);
		break;
	case OPLUS_VER_OPERATOR_NAME:
		seq_printf(s, "%d", ocdt ? (int)ocdt->scdt.operator_id : -EINVAL);
		break;
	case OPLUS_VER_OCP:
		if (ocdt)
			seq_printf(s, "ocp: %u 0x%x %u 0x%x %c %c",
				   ocdt->scdt.pmic_ocp[0],
				   ocdt->scdt.pmic_ocp[1],
				   ocdt->scdt.pmic_ocp[2],
				   ocdt->scdt.pmic_ocp[3],
				   ocdt->scdt.pmic_ocp[4],
				   ocdt->scdt.pmic_ocp[5]);
		break;
	case OPLUS_VER_SERIAL_ID:
		seq_printf(s, "0x%x", oplus_serial_id);
		break;
	case OPLUS_VER_ENG_VERSION:
		seq_printf(s, "%d", ocdt ? (int)ocdt->ecdt.version : -EINVAL);
		break;
	case OPLUS_VER_CONFIDENTIAL:
		seq_printf(s, "%d",
			   ocdt ? (int)ocdt->ecdt.is_confidential : -EINVAL);
		break;
	case OPLUS_VER_CDT:
		seq_printf(s, "%d", oplus_cdt_integrity ? 1 : 0);
		break;
	case OPLUS_VER_FEATURE:
		if (ocdt) {
			for (i = 0; i < OPLUS_OCDT_FEATURE_CNT; i++)
				seq_printf(s, "%u\t", ocdt->bcdt.feature[i]);
			seq_putc(s, '\n');
		}
		break;
	default:
		break;
	}

	return 0;
}

static int oplus_version_open(struct inode *inode, struct file *file)
{
	return single_open(file, oplus_version_show, pde_data(inode));
}

static const struct proc_ops oplus_version_proc_ops = {
	.proc_open = oplus_version_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static void __init oplus_parse_bootargs_info(void)
{
	static const char serial_key[] = "androidboot.serialno=";
	static const char cdt_key[] = "cdt_integrity=";
	struct device_node *chosen;
	const char *args, *word;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return;

	if (!of_property_read_string(chosen, "bootargs", &args)) {
		for (word = args; (word = strstr(word, serial_key));
		     word += sizeof(serial_key) - 1) {
			char token[17];
			size_t len = 0;
			const char *p;
			u32 val;

			if (word != args && !isspace(word[-1]))
				continue;
			p = word + sizeof(serial_key) - 1;
			while (p[len] && !isspace(p[len]) && len < sizeof(token) - 1)
				len++;
			memcpy(token, p, len);
			token[len] = '\0';
			if (!kstrtou32(token, 16, &val)) {
				oplus_serial_id = val;
				break;
			}
		}

		for (word = args; (word = strstr(word, cdt_key));
		     word += sizeof(cdt_key) - 1) {
			if (word != args && !isspace(word[-1]))
				continue;
			if (word[sizeof(cdt_key) - 1] == '1')
				oplus_cdt_integrity = true;
			break;
		}
	}

	of_node_put(chosen);
}

struct proc_dir_entry *oplus_devinfo_get_dir(void)
{
	mutex_lock(&oplus_devinfo_lock);
	if (!oplus_devinfo_dir)
		oplus_devinfo_dir = proc_mkdir("devinfo", NULL);
	mutex_unlock(&oplus_devinfo_lock);
	return oplus_devinfo_dir;
}
EXPORT_SYMBOL_GPL(oplus_devinfo_get_dir);

static int __init oplus_read_ddr_type(u32 *ddr_type)
{
	struct device_node *mem;

	mem = of_find_node_by_path("/memory");
	if (mem) {
		int ret = of_property_read_u32(mem, "ddr_device_type", ddr_type);

		of_node_put(mem);
		if (!ret)
			return 0;
	}

	for_each_node_by_type(mem, "memory") {
		if (!of_property_read_u32(mem, "ddr_device_type", ddr_type)) {
			of_node_put(mem);
			return 0;
		}
	}

	return -ENOENT;
}

static int oplus_devinfo_ddr_type_show(struct seq_file *s, void *data)
{
	seq_printf(s, "Device version:\t\t%s\n", oplus_ddr_type_str);
	return 0;
}

static void __init oplus_devinfo_init_ddr_type(void)
{
	struct proc_dir_entry *dir;
	u32 ddr_type = 0;
	int ret;

	ret = oplus_read_ddr_type(&ddr_type);
	if (!ret) {
		if (ddr_type == OPLUS_DDR_TYPE_LPDDR5 ||
		    ddr_type == OPLUS_DDR_TYPE_LPDDR5X)
			oplus_ddr_type_str = "DDR5";
		else if (ddr_type == OPLUS_DDR_TYPE_LPDDR4 ||
			 ddr_type == OPLUS_DDR_TYPE_LPDDR4X)
			oplus_ddr_type_str = "DDR4";
		else
			pr_warn("oplus_devinfo: unrecognized ddr_device_type=%#x\n",
				ddr_type);
	} else {
		pr_warn("oplus_devinfo: ddr_device_type absent in DT (%d)\n",
			ret);
	}

	dir = oplus_devinfo_get_dir();
	if (!dir || !proc_create_single("ddr_type", 0444, dir,
					oplus_devinfo_ddr_type_show)) {
		pr_err("oplus_devinfo: failed to create /proc/devinfo/ddr_type\n");
		return;
	}

	pr_info("oplus_devinfo: /proc/devinfo/ddr_type=%s (dt=%#x)\n",
		oplus_ddr_type_str, ddr_type);
}

static int __init oplus_parse_sim_mode(void)
{
	static const char key[] = "simcardnum.doublesim=";
	struct device_node *chosen;
	const char *args, *word;
	int ret, mode = -EINVAL;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENOENT;
	ret = of_property_read_string(chosen, "bootargs", &args);
	if (ret)
		goto out;
	for (word = args; (word = strstr(word, key)); word += sizeof(key) - 1) {
		char value = word[sizeof(key) - 1];

		if (word != args && !isspace(word[-1]))
			continue;
		if (mode >= 0 || (value != '0' && value != '1') ||
		    (word[sizeof(key)] && !isspace(word[sizeof(key)]))) {
			mode = -EINVAL;
			break;
		}
		mode = value - '0';
	}
	ret = mode;
out:
	of_node_put(chosen);
	return ret;
}

static int __init oplus_manifest_init(void)
{
	static const char * const manifest[] = {
		"/vendor/odm/etc/vintf/manifest_ssss.xml",
		"/vendor/odm/etc/vintf/manifest_dsds.xml",
	};
	static const char * const telephony[] = {
		"/vendor/odm/etc/vintf/telephony_manifest_ssss.xml",
		"/vendor/odm/etc/vintf/telephony_manifest_dsds.xml",
	};
	static const struct {
		const char *name;
		enum oplus_version_field field;
	} version_nodes[] = {
		{ "prjName", OPLUS_VER_PRJ_NAME },
		{ "pcbVersion", OPLUS_VER_PCB_VERSION },
		{ "oplusBootmode", OPLUS_VER_BOOTMODE },
		{ "RFType", OPLUS_VER_RF_TYPE },
		{ "operatorName", OPLUS_VER_OPERATOR_NAME },
		{ "ocp", OPLUS_VER_OCP },
		{ "serialID", OPLUS_VER_SERIAL_ID },
		{ "engVersion", OPLUS_VER_ENG_VERSION },
		{ "isConfidential", OPLUS_VER_CONFIDENTIAL },
		{ "cdt", OPLUS_VER_CDT },
		{ "feature", OPLUS_VER_FEATURE },
	};
	struct proc_dir_entry *version, *network;
	unsigned int i;
	u32 project;
	int mode;

	if (of_property_read_u32(of_root, "oplus,dtsi_no", &project))
		return 0;

	oplus_dt_project = project;
	oplus_parse_bootargs_info();
	oplus_devinfo_init_ddr_type();

	mode = oplus_parse_sim_mode();
	if (mode < 0) {
		pr_warn("oplus_manifest: simcardnum.doublesim absent (%d), defaulting to dsds\n",
			mode);
		mode = 1;
	}

	version = proc_mkdir("oplusVersion", NULL);
	if (!version)
		return -ENOMEM;
	if (!proc_symlink("manifest", version, manifest[mode]) ||
	    !proc_symlink("telephony_manifest", version, telephony[mode]))
		goto remove_version;

	for (i = 0; i < ARRAY_SIZE(version_nodes); i++) {
		if (!proc_create_data(version_nodes[i].name, 0444, version,
				      &oplus_version_proc_ops,
				      (void *)(uintptr_t)version_nodes[i].field))
			goto remove_version;
	}

	network = proc_mkdir("oplusManifest", NULL);
	if (!network)
		goto remove_version;
	if (!proc_symlink("network_manifest", network, telephony[mode])) {
		proc_remove(network);
		goto remove_version;
	}

	pr_info("oplus_manifest: project=%u manifest links ready (%s)\n",
		project, mode ? "dsds" : "ssss");
	return 0;

remove_version:
	proc_remove(version);
	return -ENOMEM;
}
arch_initcall(oplus_manifest_init);
